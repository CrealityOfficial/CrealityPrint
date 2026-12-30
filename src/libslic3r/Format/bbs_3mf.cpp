#include "../libslic3r.h"
#include <array>
#include "../Exception.hpp"
#include "../Model.hpp"
#include "../ModelObject.hpp"
#include "../ModelVolume.hpp"
#include "../ModelInstance.hpp"
#include "../Preset.hpp"
#include "../LegacyK3Project.hpp"
#include "../NozzleProfileMigration.hpp"
#include "../Utils.hpp"
#include "../LocalesUtils.hpp"
#include "../GCode.hpp"
#include "../Geometry.hpp"
#include "../GCode/ThumbnailData.hpp"
#include "../Semver.hpp"
#include "../Time.hpp"
#include "../MixedFilament.hpp"
#include "../TextureMapping.hpp"
#include "../VirtualFilamentResolver.hpp"
#include "../ImageProjectionRawAtlas.hpp"

#include "../I18N.hpp"
#include "boost/date_time/posix_time/posix_time_duration.hpp"

#include "bbs_3mf.hpp"
#include "DualWall3mf.hpp"
#include "ThreeMFArchive.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <iomanip>
#include <iterator>
#include <locale>
#include <fstream>
#include <thread>
#include <chrono>
#include <future>
#include <atomic>
#include <charconv>
#include <set>

#include <boost/assign.hpp>
#include <boost/bimap.hpp>

#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem.hpp>
#include <boost/date_time/posix_time/posix_time.hpp>
#include <ctime> 
#include <boost/lexical_cast.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/spirit/include/karma.hpp>
#include <boost/spirit/include/qi_int.hpp>
#include <boost/log/trivial.hpp>
#include <boost/beast/core/detail/base64.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <boost/foreach.hpp>
#include <openssl/md5.h>

namespace pt = boost::property_tree;

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_reduce.h>

#include <expat.h>
#include <png.h>
#include <Eigen/Dense>
#include "miniz_extension.hpp"
#include "nlohmann/json.hpp"

#include "TextConfiguration.hpp"
#include "EmbossShape.hpp"
#include "ExPolygonSerialize.hpp" 

#include "NSVGUtils.hpp"

#include <fast_float/fast_float.h>
#include <string>
#include <cmath>
#include <regex>
// Slightly faster than sprintf("%.9g"), but there is an issue with the karma floating point formatter,
// https://github.com/boostorg/spirit/pull/586
// where the exported string is one digit shorter than it should be to guarantee lossless round trip.
// The code is left here for the ocasion boost guys improve.
#define EXPORT_3MF_USE_SPIRIT_KARMA_FP 0

#define WRITE_ZIP_LANGUAGE_ENCODING 1

// @see https://commons.apache.org/proper/commons-compress/apidocs/src-html/org/apache/commons/compress/archivers/zip/AbstractUnicodeExtraField.html
struct ZipUnicodePathExtraField
{
    static std::string encode(std::string const& u8path, std::string const& path) {
        std::string extra;
        if (u8path != path) {
            // 0x7075 - for Unicode filenames
            extra.push_back('\x75');
            extra.push_back('\x70');
            boost::uint16_t len = 5 + u8path.length();
            extra.push_back((char)(len & 0xff));
            extra.push_back((char)(len >> 8));
            auto crc = mz_crc32(0, (unsigned char *) path.c_str(), path.length());
            extra.push_back('\x01'); // version 1
            extra.append((char *)&crc, (char *)&crc + 4); // Little Endian
            extra.append(u8path);
        }
        return extra;
    }
};

// VERSION NUMBERS
// 0 : .3mf, files saved by older slic3r or other applications. No version definition in them.
// 1 : Introduction of 3mf versioning. No other change in data saved into 3mf files.
// 2 : Volumes' matrices and source data added to Metadata/Slic3r_PE_model.config file, meshes transformed back to their coordinate system on loading.
// WARNING !! -> the version number has been rolled back to 1
//               the next change should use 3
const unsigned int VERSION_BBS_3MF = 1;
// Allow loading version 2 file as well.
const unsigned int VERSION_BBS_3MF_COMPATIBLE = 2;
const char* BBS_3MF_VERSION1 = "bamboo_slicer:Version3mf"; // definition of the metadata name saved into .model file
const char* BBS_3MF_VERSION = "BambuStudio:3mfVersion"; //compatible with prusa currently
// Painting gizmos data version numbers
// 0 : initial version of fdm, seam, mm
const unsigned int FDM_SUPPORTS_PAINTING_VERSION = 0;
const unsigned int SEAM_PAINTING_VERSION         = 0;
const unsigned int MM_PAINTING_VERSION           = 0;

const std::string BBS_FDM_SUPPORTS_PAINTING_VERSION = "BambuStudio:FdmSupportsPaintingVersion";
const std::string BBS_SEAM_PAINTING_VERSION         = "BambuStudio:SeamPaintingVersion";
const std::string BBS_MM_PAINTING_VERSION           = "BambuStudio:MmPaintingVersion";
const std::string BBL_MODEL_ID_TAG                  = "model_id";
const std::string BBL_MODEL_NAME_TAG                = "Title";
const std::string BBL_ORIGIN_TAG                    = "Origin";
const std::string BBL_DESIGNER_TAG                  = "Designer";
const std::string BBL_DESIGNER_USER_ID_TAG          = "DesignerUserId";
const std::string BBL_DESIGNER_COVER_FILE_TAG       = "DesignerCover";
const std::string BBL_DESCRIPTION_TAG               = "Description";
const std::string BBL_COPYRIGHT_TAG                 = "CopyRight";
const std::string BBL_COPYRIGHT_NORMATIVE_TAG       = "Copyright";
const std::string BBL_LICENSE_TAG                   = "License";
const std::string BBL_REGION_TAG                    = "Region";
const std::string BBL_MODIFICATION_TAG              = "ModificationDate";
const std::string BBL_CREATION_DATE_TAG             = "CreationDate";
const std::string BBL_APPLICATION_TAG               = "Application";
const std::string BBL_MAKERLAB_TAG                  = "MakerLab";
const std::string BBL_MAKERLAB_VERSION_TAG          = "MakerLabVersion";


const std::string BBL_PROFILE_TITLE_TAG             = "ProfileTitle";
const std::string BBL_PROFILE_COVER_TAG             = "ProfileCover";
const std::string BBL_PROFILE_DESCRIPTION_TAG       = "ProfileDescription";
const std::string BBL_PROFILE_USER_ID_TAG           = "ProfileUserId";
const std::string BBL_PROFILE_USER_NAME_TAG         = "ProfileUserName";

const std::string MODEL_FOLDER = "3D/";
const std::string MODEL_EXTENSION = ".model";
const std::string MODEL_FILE = "3D/3dmodel.model"; // << this is the only format of the string which works with CURA
const std::string MODEL_RELS_FILE = "3D/_rels/3dmodel.model.rels";
//BBS: add metadata_folder
const std::string METADATA_DIR = "Metadata/";
const std::string ACCESOR_DIR = "accesories/";
const std::string GCODE_EXTENSION = ".gcode";
const std::string THUMBNAIL_EXTENSION = ".png";
const std::string CALIBRATION_INFO_EXTENSION = ".json";
const std::string CONTENT_TYPES_FILE = "[Content_Types].xml";
const std::string RELATIONSHIPS_FILE = "_rels/.rels";
const std::string THUMBNAIL_FILE = "Metadata/plate_1.png";
const std::string THUMBNAIL_FOR_PRINTER_FILE = "Metadata/bbl_thumbnail.png";
const std::string PRINTER_THUMBNAIL_SMALL_FILE = "/Auxiliaries/.thumbnails/thumbnail_small.png";
const std::string PRINTER_THUMBNAIL_MIDDLE_FILE = "/Auxiliaries/.thumbnails/thumbnail_middle.png";
const std::string _3MF_COVER_FILE = "/Auxiliaries/.thumbnails/thumbnail_3mf.png";
const std::string CREALITY_CONFIG_FILE = "Metadata/creality.config";
//const std::string PRINT_CONFIG_FILE = "Metadata/Slic3r_PE.config";
//const std::string MODEL_CONFIG_FILE = "Metadata/Slic3r_PE_model.config";
const std::string BBS_PRINT_CONFIG_FILE = "Metadata/print_profile.config";
const std::string BBS_PROJECT_CONFIG_FILE = "Metadata/project_settings.config";
const std::string BBS_MODEL_CONFIG_FILE = "Metadata/model_settings.config";
const std::string BBS_MODEL_CONFIG_RELS_FILE = "Metadata/_rels/model_settings.config.rels";
const std::string SLICE_INFO_CONFIG_FILE = "Metadata/slice_info.config";
const std::string ASSEMBLY_TREE_FILE = "Metadata/assembly_tree.json";
const std::string ASSEMBLY_STEP_JSON_FILE = "Metadata/assembly_step.json";
const std::string ASSEMBLY_MODEL_FILE = "Metadata/assembly_model.json";
constexpr mz_uint64 ASSEMBLY_JSON_MAX_UNCOMPRESSED_SIZE = 64ull * 1024ull * 1024ull;
const std::string BBS_LAYER_HEIGHTS_PROFILE_FILE = "Metadata/layer_heights_profile.txt";
const std::string LAYER_CONFIG_RANGES_FILE = "Metadata/layer_config_ranges.xml";
const std::string BRIM_EAR_POINTS_FILE = "Metadata/brim_ear_points.txt";
/*const std::string SLA_SUPPORT_POINTS_FILE = "Metadata/Slic3r_PE_sla_support_points.txt";
const std::string SLA_DRAIN_HOLES_FILE = "Metadata/Slic3r_PE_sla_drain_holes.txt";*/
const std::string CUSTOM_GCODE_PER_PRINT_Z_FILE = "Metadata/custom_gcode_per_layer.xml";
const std::string AUXILIARY_DIR = "Auxiliaries/";
const std::string PROJECT_EMBEDDED_PRINT_PRESETS_FILE = "Metadata/print_setting_";
const std::string PROJECT_EMBEDDED_SLICE_PRESETS_FILE = "Metadata/process_settings_";
const std::string PROJECT_EMBEDDED_FILAMENT_PRESETS_FILE = "Metadata/filament_settings_";
const std::string PROJECT_EMBEDDED_PRINTER_PRESETS_FILE = "Metadata/machine_settings_";
const std::string CUT_INFORMATION_FILE = "Metadata/cut_information.xml";


static constexpr const char* MODEL_TAG = "model";
static constexpr const char* RESOURCES_TAG = "resources";
static constexpr const char* MATERIALS_NAMESPACE =
    "http://schemas.microsoft.com/3dmanufacturing/material/2015/02";

static std::vector<std::string> material_prefixes(const char **attributes, unsigned int count)
{
    std::vector<std::string> result;
    for (unsigned int i = 0; i + 1 < count; i += 2) {
        const std::string name = attributes[i];
        if (attributes[i + 1] != nullptr && std::strcmp(attributes[i + 1], MATERIALS_NAMESPACE) == 0) {
            if (name == "xmlns")
                result.emplace_back();
            else if (name.compare(0, 6, "xmlns:") == 0)
                result.push_back(name.substr(6));
        }
    }
    return result;
}

static bool is_material_element(const char *name, const std::vector<std::string> &prefixes, const char *local)
{
    for (const std::string &prefix : prefixes) {
        if ((prefix.empty() && std::strcmp(name, local) == 0) ||
            (!prefix.empty() && std::strcmp(name, (prefix + ":" + local).c_str()) == 0))
            return true;
    }
    return false;
}
static constexpr const char* TEXTURE_2D_TAG = "m:texture2d";
static constexpr const char* TEXTURE_2D_GROUP_TAG = "m:texture2dgroup";
static constexpr const char* TEX2COORD_TAG = "m:tex2coord";
static constexpr const char* OBJECT_TAG = "object";
static constexpr const char* MESH_TAG = "mesh";
static constexpr const char* MESH_STAT_TAG = "mesh_stat";
static constexpr const char* VERTICES_TAG = "vertices";
static constexpr const char* VERTEX_TAG = "vertex";
static constexpr const char* TRIANGLES_TAG = "triangles";
static constexpr const char* TRIANGLE_TAG = "triangle";
static constexpr const char* COMPONENTS_TAG = "components";
static constexpr const char* COMPONENT_TAG = "component";
static constexpr const char* BUILD_TAG = "build";
static constexpr const char* ITEM_TAG = "item";
static constexpr const char* METADATA_TAG = "metadata";
static constexpr const char* FILAMENT_TAG = "filament";
static constexpr const char* SLICE_WARNING_TAG = "warning";
static constexpr const char* WARNING_MSG_TAG = "msg";
static constexpr const char *FILAMENT_ID_TAG   = "id";
static constexpr const char* FILAMENT_TYPE_TAG = "type";
static constexpr const char *FILAMENT_COLOR_TAG = "color";
static constexpr const char *FILAMENT_USED_M_TAG = "used_m";
static constexpr const char *FILAMENT_USED_G_TAG = "used_g";
static constexpr const char *FILAMENT_TRAY_INFO_ID_TAG     = "tray_info_idx";


static constexpr const char* CONFIG_TAG = "config";
static constexpr const char* VOLUME_TAG = "volume";
static constexpr const char* PART_TAG = "part";
static constexpr const char* PLATE_TAG = "plate";
static constexpr const char* INSTANCE_TAG = "model_instance";
//BBS
static constexpr const char* ASSEMBLE_TAG = "assemble";
static constexpr const char* ASSEMBLE_ITEM_TAG = "assemble_item";
static constexpr const char* SLICE_HEADER_TAG = "header";
static constexpr const char* SLICE_HEADER_ITEM_TAG = "header_item";

// Deprecated: text_info
static constexpr const char* TEXT_INFO_TAG        = "text_info";
static constexpr const char* TEXT_ATTR            = "text";
static constexpr const char* FONT_NAME_ATTR       = "font_name";
static constexpr const char* FONT_INDEX_ATTR      = "font_index";
static constexpr const char* FONT_SIZE_ATTR       = "font_size";
static constexpr const char* THICKNESS_ATTR       = "thickness";
static constexpr const char* EMBEDED_DEPTH_ATTR   = "embeded_depth";
static constexpr const char* ROTATE_ANGLE_ATTR    = "rotate_angle";
static constexpr const char* TEXT_GAP_ATTR        = "text_gap";
static constexpr const char* BOLD_ATTR            = "bold";
static constexpr const char* ITALIC_ATTR          = "italic";
static constexpr const char* SURFACE_TEXT_ATTR    = "surface_text";
static constexpr const char* KEEP_HORIZONTAL_ATTR = "keep_horizontal";
static constexpr const char* HIT_MESH_ATTR        = "hit_mesh";
static constexpr const char* HIT_POSITION_ATTR    = "hit_position";
static constexpr const char* HIT_NORMAL_ATTR      = "hit_normal";

// BBS: encrypt
static constexpr const char* RELATIONSHIP_TAG = "Relationship";
static constexpr const char* PID_ATTR = "pid";
static constexpr const char* PINDEX_ATTR = "pindex";
static constexpr const char* P1_ATTR = "p1";
static constexpr const char* P2_ATTR = "p2";
static constexpr const char* P3_ATTR = "p3";
static constexpr const char* PUUID_ATTR = "p:UUID";
static constexpr const char* PUUID_LOWER_ATTR = "p:uuid";
static constexpr const char* PPATH_ATTR = "p:path";
static constexpr const char *OBJECT_UUID_SUFFIX = "-61cb-4c03-9d28-80fed5dfa1dc";
static constexpr const char *OBJECT_UUID_SUFFIX2 = "-71cb-4c03-9d28-80fed5dfa1dc";
static constexpr const char *SUB_OBJECT_UUID_SUFFIX = "-81cb-4c03-9d28-80fed5dfa1dc";
static constexpr const char *COMPONENT_UUID_SUFFIX = "-b206-40ff-9872-83e8017abed1";
static constexpr const char* BUILD_UUID = "2c7c17d8-22b5-4d84-8835-1976022ea369";
static constexpr const char* BUILD_UUID_SUFFIX = "-b1ec-4553-aec9-835e5b724bb4";
static constexpr const char* TARGET_ATTR = "Target";
static constexpr const char* RELS_TYPE_ATTR = "Type";

static constexpr const char* UNIT_ATTR = "unit";
static constexpr const char* NAME_ATTR = "name";
static constexpr const char* COLOR_ATTR = "color";
static constexpr const char* TYPE_ATTR = "type";
static constexpr const char* ID_ATTR = "id";
static constexpr const char* X_ATTR = "x";
static constexpr const char* Y_ATTR = "y";
static constexpr const char* Z_ATTR = "z";
static constexpr const char* U_ATTR = "u";
static constexpr const char* V_ATTR = "v";
static constexpr const char* V1_ATTR = "v1";
static constexpr const char* V2_ATTR = "v2";
static constexpr const char* V3_ATTR = "v3";
static constexpr const char* OBJECTID_ATTR = "objectid";
static constexpr const char* TRANSFORM_ATTR = "transform";
// BBS
static constexpr const char* OFFSET_ATTR = "offset";
static constexpr const char* VOLUMEID_ATTR = "volume_id";
static constexpr const char* PRINTABLE_ATTR = "printable";
static constexpr const char* AUTO_DROP_ATTR = "auto_drop";
static constexpr const char* INSTANCESCOUNT_ATTR = "instances_count";
static constexpr const char* CUSTOM_SUPPORTS_ATTR = "paint_supports";
static constexpr const char* CUSTOM_FUZZY_SKIN_ATTR  = "paint_fuzzy_skin";
static constexpr const char* CUSTOM_SEAM_ATTR = "paint_seam";
static constexpr const char* MMU_SEGMENTATION_ATTR = "paint_color";
static constexpr const char* TEXTURE_MAPPING_COLOR_ATTR = "texture_mapping_color";
// BBS
static constexpr const char* FACE_PROPERTY_ATTR = "face_property";

static constexpr const char* KEY_ATTR = "key";
static constexpr const char* VALUE_ATTR = "value";
static constexpr const char* TEXID_ATTR = "texid";
static constexpr const char* PATH_ATTR = "path";
static constexpr const char* CONTENTTYPE_ATTR = "contenttype";
static constexpr const char* TILESTYLEU_ATTR = "tilestyleu";
static constexpr const char* TILESTYLEV_ATTR = "tilestylev";
static constexpr const char* FILTER_ATTR = "filter";
static constexpr const char* FIRST_TRIANGLE_ID_ATTR = "firstid";
static constexpr const char* LAST_TRIANGLE_ID_ATTR = "lastid";
static constexpr const char* SUBTYPE_ATTR = "subtype";
static constexpr const char* LOCK_ATTR = "locked";
static constexpr const char* BED_TYPE_ATTR = "bed_type";
static constexpr const char* PRINT_SEQUENCE_ATTR = "print_sequence";
static constexpr const char* FIRST_LAYER_PRINT_SEQUENCE_ATTR = "first_layer_print_sequence";
static constexpr const char* FIRST_LAYER_SEQUENCE_CHOICE_ATTR = "first_layer_sequence_choice";
static constexpr const char* OTHER_LAYERS_PRINT_SEQUENCE_ATTR = "other_layers_print_sequence";
static constexpr const char* OTHER_LAYERS_SEQUENCE_CHOICE_ATTR = "other_layers_sequence_choice";
static constexpr const char* OTHER_LAYERS_PRINT_SEQUENCE_NUMS_ATTR = "other_layers_print_sequence_nums";
static constexpr const char* SPIRAL_VASE_MODE = "spiral_mode";
static constexpr const char* GCODE_FILE_ATTR = "gcode_file";
static constexpr const char* THUMBNAIL_FILE_ATTR = "thumbnail_file";
static constexpr const char* NO_LIGHT_THUMBNAIL_FILE_ATTR = "thumbnail_no_light_file";
static constexpr const char* TOP_FILE_ATTR = "top_file";
static constexpr const char* PICK_FILE_ATTR = "pick_file";
static constexpr const char* PATTERN_FILE_ATTR = "pattern_file";
static constexpr const char* PATTERN_BBOX_FILE_ATTR = "pattern_bbox_file";
static constexpr const char* OBJECT_ID_ATTR = "object_id";
static constexpr const char* INSTANCEID_ATTR = "instance_id";
static constexpr const char* IDENTIFYID_ATTR = "identify_id";
static constexpr const char* PLATERID_ATTR = "plater_id";
static constexpr const char* PLATER_NAME_ATTR = "plater_name";
static constexpr const char* PLATE_IDX_ATTR = "index";
static constexpr const char* PRINTER_MODEL_ID_ATTR = "printer_model_id";
static constexpr const char* NOZZLE_DIAMETERS_ATTR = "nozzle_diameters";
static constexpr const char* SLICE_PREDICTION_ATTR = "prediction";
static constexpr const char* SLICE_WEIGHT_ATTR = "weight";
static constexpr const char* TIMELAPSE_TYPE_ATTR = "timelapse_type";
static constexpr const char* TIMELAPSE_ERROR_CODE_ATTR = "timelapse_error_code";
static constexpr const char* OUTSIDE_ATTR = "outside";
static constexpr const char* SUPPORT_USED_ATTR = "support_used";
static constexpr const char* LABEL_OBJECT_ENABLED_ATTR = "label_object_enabled";
static constexpr const char* SKIPPED_ATTR = "skipped";

static constexpr const char* OBJECT_TYPE = "object";
static constexpr const char* VOLUME_TYPE = "volume";
static constexpr const char* PART_TYPE = "part";

static constexpr const char* NAME_KEY = "name";
static constexpr const char* VOLUME_TYPE_KEY = "volume_type";
static constexpr const char* PART_TYPE_KEY = "part_type";
static constexpr const char* MATRIX_KEY = "matrix";
static constexpr const char* SOURCE_FILE_KEY = "source_file";
static constexpr const char* SOURCE_OBJECT_ID_KEY = "source_object_id";
static constexpr const char* SOURCE_VOLUME_ID_KEY = "source_volume_id";
static constexpr const char* SOURCE_OFFSET_X_KEY = "source_offset_x";
static constexpr const char* SOURCE_OFFSET_Y_KEY = "source_offset_y";
static constexpr const char* SOURCE_OFFSET_Z_KEY = "source_offset_z";
static constexpr const char* SOURCE_IN_INCHES    = "source_in_inches";
static constexpr const char* SOURCE_IN_METERS    = "source_in_meters";
static constexpr const char* SURFACE_COLOR_SOURCE_KEY = "surface_color_source";
static constexpr const char* SURFACE_COLOR_SOURCE_IMAGE_TEXTURE = "image_texture";
static constexpr const char* SURFACE_COLOR_SOURCE_RAW_ATLAS = "raw_atlas";
static constexpr const char* RAW_ATLAS_PART_KEY = "raw_atlas_part";
static constexpr const char* IMAGE_TEXTURE_SCHEMA_VERSION_KEY = "image_texture_schema_version";
static constexpr const char* IMAGE_TEXTURE_SCHEMA_VERSION = "1";
static constexpr const char* IMAGE_TEXTURE_UV_ORIGIN_KEY = "image_texture_uv_origin";
static constexpr const char* IMAGE_TEXTURE_ALPHA_MODE_KEY = "image_texture_alpha_mode";
static constexpr const char* UV_MAP_GENERATOR_VERSION_KEY = "uv_map_generator_version";

static constexpr const char *MODEL_TEXTURE_REL_TYPE = "http://schemas.microsoft.com/3dmanufacturing/2013/01/3dtexture";
static constexpr const char *MODEL_TEXTURE_CONTENT_TYPE = "application/vnd.ms-package.3dmanufacturing-3dmodeltexture";

static constexpr const char* MESH_SHARED_KEY = "mesh_shared";
static constexpr const char* PART_GUID_KEY = "uuid";
static constexpr const char* ASSEMBLY_SRC_GUID_KEY = "assembly_src_guid";

static constexpr const char* MESH_STAT_EDGES_FIXED          = "edges_fixed";
static constexpr const char* MESH_STAT_DEGENERATED_FACETS   = "degenerate_facets";
static constexpr const char* MESH_STAT_FACETS_REMOVED       = "facets_removed";
static constexpr const char* MESH_STAT_FACETS_RESERVED      = "facets_reversed";
static constexpr const char* MESH_STAT_BACKWARDS_EDGES      = "backwards_edges";

// Store / load of TextConfiguration
static constexpr const char *TEXT_TAG = "slic3rpe:text";
static constexpr const char *TEXT_DATA_ATTR = "text";
// TextConfiguration::EmbossStyle
static constexpr const char *STYLE_NAME_ATTR      = "style_name";
static constexpr const char *FONT_DESCRIPTOR_ATTR = "font_descriptor";
static constexpr const char *FONT_DESCRIPTOR_TYPE_ATTR = "font_descriptor_type";

// TextConfiguration::FontProperty
static constexpr const char *CHAR_GAP_ATTR    = "char_gap";
static constexpr const char *LINE_GAP_ATTR    = "line_gap";
static constexpr const char *LINE_HEIGHT_ATTR = "line_height";
static constexpr const char *BOLDNESS_ATTR    = "boldness";
static constexpr const char *SKEW_ATTR        = "skew";
static constexpr const char *PER_GLYPH_ATTR   = "per_glyph";
static constexpr const char *HORIZONTAL_ALIGN_ATTR  = "horizontal";
static constexpr const char *VERTICAL_ALIGN_ATTR    = "vertical";
static constexpr const char *COLLECTION_NUMBER_ATTR = "collection";

static constexpr const char *FONT_FAMILY_ATTR    = "family";
static constexpr const char *FONT_FACE_NAME_ATTR = "face_name";
static constexpr const char *FONT_STYLE_ATTR     = "style";
static constexpr const char *FONT_WEIGHT_ATTR    = "weight";

// Store / load of EmbossShape
static constexpr const char *SHAPE_TAG = "slic3rpe:shape";
static constexpr const char *SHAPE_SCALE_ATTR   = "scale";
static constexpr const char *UNHEALED_ATTR = "unhealed";
static constexpr const char *SVG_FILE_PATH_ATTR = "filepath";
static constexpr const char *SVG_FILE_PATH_IN_3MF_ATTR = "filepath3mf";

// EmbossProjection
static constexpr const char *DEPTH_ATTR       = "depth";
static constexpr const char *USE_SURFACE_ATTR = "use_surface";
// static constexpr const char *FIX_TRANSFORMATION_ATTR = "transform";


static const std::string appName3mf = "Creality_Print";
static const std::string fileVersion3mf = "1.0";
static const std::string fileType3mf = "Undefined";


const unsigned int BBS_VALID_OBJECT_TYPES_COUNT = 2;
const char* BBS_VALID_OBJECT_TYPES[] =
{
    "model",
    "other"
};

const char* BBS_INVALID_OBJECT_TYPES[] =
{
    "solidsupport",
    "support",
    "surface"
};

template <typename T>
struct hex_wrap
{
    T t;
};

namespace std {
    template <class _Elem, class _Traits, class _Arg>
    basic_ostream<_Elem, _Traits>& operator<<(basic_ostream<_Elem, _Traits>& ostr,
        const hex_wrap<_Arg>& wrap) { // insert by calling function with output stream and argument
        auto of = ostr.fill('0');
        ostr << setw(sizeof(_Arg) * 2) << std::hex << wrap.t;
        ostr << std::dec << setw(0);
        ostr.fill(of);
        return ostr;
    }
}

class version_error : public Slic3r::FileIOError
{
public:
    version_error(const std::string& what_arg) : Slic3r::FileIOError(what_arg) {}
    version_error(const char* what_arg) : Slic3r::FileIOError(what_arg) {}
};

const char* bbs_get_attribute_value_charptr(const char** attributes, unsigned int attributes_size, const char* attribute_key)
{
    if ((attributes == nullptr) || (attributes_size == 0) || (attributes_size % 2 != 0) || (attribute_key == nullptr))
        return nullptr;

    for (unsigned int a = 0; a < attributes_size; a += 2) {
        if (::strcmp(attributes[a], attribute_key) == 0)
            return attributes[a + 1];
    }

    return nullptr;
}

std::string bbs_get_attribute_value_string(const char** attributes, unsigned int attributes_size, const char* attribute_key)
{
    const char* text = bbs_get_attribute_value_charptr(attributes, attributes_size, attribute_key);
    return (text != nullptr) ? text : "";
}

float bbs_get_attribute_value_float(const char** attributes, unsigned int attributes_size, const char* attribute_key)
{
    float value = 0.0f;
    if (const char *text = bbs_get_attribute_value_charptr(attributes, attributes_size, attribute_key); text != nullptr)
        fast_float::from_chars(text, text + strlen(text), value);
    return value;
}

int bbs_get_attribute_value_int(const char** attributes, unsigned int attributes_size, const char* attribute_key)
{
    int value = 0;
    if (const char *text = bbs_get_attribute_value_charptr(attributes, attributes_size, attribute_key); text != nullptr)
        boost::spirit::qi::parse(text, text + strlen(text), boost::spirit::qi::int_, value);
    return value;
}

bool bbs_get_attribute_value_bool(const char** attributes, unsigned int attributes_size, const char* attribute_key)
{
    const char* text = bbs_get_attribute_value_charptr(attributes, attributes_size, attribute_key);
    return (text != nullptr) ? (bool)::atoi(text) : true;
}

void add_vec3(std::stringstream &stream, const Slic3r::Vec3f &tr)
{
    for (unsigned r = 0; r < 3; ++r) {
        stream << tr(r);
        if (r != 2)
            stream << " ";
    }
}

Slic3r::Vec3f get_vec3_from_string(const std::string &pos_str)
{
    Slic3r::Vec3f pos(0, 0, 0);
    if (pos_str.empty())
        return pos;

    std::vector<std::string> values;
    boost::split(values, pos_str, boost::is_any_of(" "), boost::token_compress_on);

    if (values.size() != 3)
        return pos;

    for (int i = 0; i < 3; ++i)
        pos(i) = ::atof(values[i].c_str());

    return pos;
}

Slic3r::Transform3d bbs_get_transform_from_3mf_specs_string(const std::string& mat_str)
{
    // check: https://3mf.io/3d-manufacturing-format/ or https://github.com/3MFConsortium/spec_core/blob/master/3MF%20Core%20Specification.md
    // to see how matrices are stored inside 3mf according to specifications
    Slic3r::Transform3d ret = Slic3r::Transform3d::Identity();

    if (mat_str.empty())
        // empty string means default identity matrix
        return ret;

    std::vector<std::string> mat_elements_str;
    boost::split(mat_elements_str, mat_str, boost::is_any_of(" "), boost::token_compress_on);

    unsigned int size = (unsigned int)mat_elements_str.size();
    if (size != 12)
        // invalid data, return identity matrix
        return ret;

    unsigned int i = 0;
    // matrices are stored into 3mf files as 4x3
    // we need to transpose them
    for (unsigned int c = 0; c < 4; ++c) {
        for (unsigned int r = 0; r < 3; ++r) {
            ret(r, c) = ::atof(mat_elements_str[i++].c_str());
        }
    }
    return ret;
}

Slic3r::Vec3d bbs_get_offset_from_3mf_specs_string(const std::string& vec_str)
{
    Slic3r::Vec3d ofs2ass(0, 0, 0);

    if (vec_str.empty())
        // empty string means default zero offset
        return ofs2ass;

    std::vector<std::string> vec_elements_str;
    boost::split(vec_elements_str, vec_str, boost::is_any_of(" "), boost::token_compress_on);

    unsigned int size = (unsigned int)vec_elements_str.size();
    if (size != 3)
        // invalid data, return zero offset
        return ofs2ass;

    for (unsigned int i = 0; i < 3; i++) {
        ofs2ass(i) = ::atof(vec_elements_str[i].c_str());
    }

    return ofs2ass;
}

float bbs_get_unit_factor(const std::string& unit)
{
    const char* text = unit.c_str();

    if (::strcmp(text, "micron") == 0)
        return 0.001f;
    else if (::strcmp(text, "centimeter") == 0)
        return 10.0f;
    else if (::strcmp(text, "inch") == 0)
        return 25.4f;
    else if (::strcmp(text, "foot") == 0)
        return 304.8f;
    else if (::strcmp(text, "meter") == 0)
        return 1000.0f;
    else
        // default "millimeters" (see specification)
        return 1.0f;
}

bool bbs_is_valid_object_type(const std::string& type)
{
    // if the type is empty defaults to "model" (see specification)
    if (type.empty())
        return true;

    for (unsigned int i = 0; i < BBS_VALID_OBJECT_TYPES_COUNT; ++i) {
        if (::strcmp(type.c_str(), BBS_VALID_OBJECT_TYPES[i]) == 0)
            return true;
    }

    return false;
}

namespace Slic3r {

using ModelImportClock = std::chrono::steady_clock;
constexpr bool kDetailed3mfImportTimingLogs = false;

static double model_import_elapsed_ms(const ModelImportClock::time_point &start,
                                      const ModelImportClock::time_point &end = ModelImportClock::now())
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

struct ThreeMfTexture2DResource
{
    std::string                 path;
    std::string                 content_type;
    ImageTextureSamplingOptions sampling;
    bool                        valid { false };
};

struct ThreeMfTexture2DGroupResource
{
    int                                  tex_id { -1 };
    std::vector<std::pair<float, float>> coords;
    bool                                 valid { true };
};

struct ThreeMfDecodedTexture
{
    RgbaRaster  image;
    bool        valid { false };
    std::string error;
};

struct ThreeMfExportTextureResource
{
    int                   texture_id { -1 };
    int                   texture_group_id { -1 };
    std::string           texture_part_path;
    std::vector<uint32_t> triangle_texcoord_starts;
};

using VolumeToThreeMfExportTextureMap = std::map<const ModelVolume *, ThreeMfExportTextureResource>;

static bool parse_3mf_int_attribute(const char **attributes, unsigned int num_attributes,
                                    const char *key, int &value)
{
    const char *text = bbs_get_attribute_value_charptr(attributes, num_attributes, key);
    if (text == nullptr || *text == '\0')
        return false;
    const char *end = text + ::strlen(text);
    const auto result = std::from_chars(text, end, value);
    return result.ec == std::errc() && result.ptr == end;
}

static bool parse_3mf_float_attribute(const char **attributes, unsigned int num_attributes,
                                      const char *key, float &value)
{
    const char *text = bbs_get_attribute_value_charptr(attributes, num_attributes, key);
    if (text == nullptr || *text == '\0')
        return false;
    const char *end = text + ::strlen(text);
    const auto result = fast_float::from_chars(text, end, value);
    return result.ec == std::errc() && result.ptr == end && std::isfinite(value);
}

static bool parse_nonnegative_3mf_integer(const std::string &text, int32_t &value)
{
    if (text.empty())
        return false;
    int parsed = 0;
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto result = std::from_chars(begin, end, parsed);
    if (result.ec != std::errc() || result.ptr != end || parsed < 0)
        return false;
    value = int32_t(parsed);
    return true;
}

static bool parse_3mf_texture_address_mode(const std::string &text, SurfaceTextureAddressMode &mode)
{
    if (text.empty() || boost::algorithm::iequals(text, "wrap")) {
        mode = SurfaceTextureAddressMode::Repeat;
        return true;
    }
    if (boost::algorithm::iequals(text, "clamp")) {
        mode = SurfaceTextureAddressMode::Clamp;
        return true;
    }
    // SurfaceColorData cannot represent the standard mirror/none modes.
    return false;
}

static bool parse_3mf_texture_filter_mode(const std::string &text, SurfaceTextureFilterMode &mode)
{
    if (text.empty() || boost::algorithm::iequals(text, "auto") ||
        boost::algorithm::iequals(text, "linear")) {
        mode = SurfaceTextureFilterMode::Bilinear;
        return true;
    }
    if (boost::algorithm::iequals(text, "nearest")) {
        mode = SurfaceTextureFilterMode::Nearest;
        return true;
    }
    return false;
}

static const char *format_3mf_texture_address_mode(const SurfaceTextureAddressMode mode)
{
    return mode == SurfaceTextureAddressMode::Clamp ? "clamp" : "wrap";
}

static const char *format_3mf_texture_filter_mode(const SurfaceTextureFilterMode mode)
{
    return mode == SurfaceTextureFilterMode::Nearest ? "nearest" : "linear";
}

static const char *format_surface_uv_origin(const SurfaceUvOrigin origin)
{
    return origin == SurfaceUvOrigin::TopLeft ? "top_left" : "bottom_left";
}

static const char *format_raster_alpha_mode(const RgbaRasterAlphaMode mode)
{
    return mode == RgbaRasterAlphaMode::Opaque ? "opaque" : "straight";
}

static bool parse_surface_uv_origin(const std::string &text, SurfaceUvOrigin &origin)
{
    if (text.empty() || boost::algorithm::iequals(text, "bottom_left")) {
        origin = SurfaceUvOrigin::BottomLeft;
        return true;
    }
    if (boost::algorithm::iequals(text, "top_left")) {
        origin = SurfaceUvOrigin::TopLeft;
        return true;
    }
    return false;
}

static bool parse_raster_alpha_mode(const std::string &text, RgbaRasterAlphaMode &mode)
{
    if (boost::algorithm::iequals(text, "straight")) {
        mode = RgbaRasterAlphaMode::Straight;
        return true;
    }
    if (boost::algorithm::iequals(text, "opaque")) {
        mode = RgbaRasterAlphaMode::Opaque;
        return true;
    }
    return false;
}

static bool safe_3mf_texture_part_path(std::string path, std::string &normalized)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    while (!path.empty() && path.front() == '/')
        path.erase(path.begin());
    if (path.empty() || path == ".." || boost::algorithm::starts_with(path, "../") ||
        boost::algorithm::ends_with(path, "/..") || path.find("/../") != std::string::npos)
        return false;
    normalized = std::move(path);
    return true;
}

static bool extract_3mf_texture_part(mz_zip_archive &archive, const std::string &path,
                                     std::vector<uint8_t> &encoded, std::string &error)
{
    constexpr uint64_t max_encoded_texture_bytes = uint64_t(512) * 1024u * 1024u;
    encoded.clear();
    std::string normalized;
    if (!safe_3mf_texture_part_path(path, normalized)) {
        error = "invalid standard 3MF texture part path";
        return false;
    }

    int index = ThreeMFArchive::locate_part(archive, normalized);
    if (index < 0) {
        const std::string native_path = encode_path(normalized.c_str());
        index = ThreeMFArchive::locate_part(archive, native_path);
    }
    if (index < 0) {
        error = "missing standard 3MF texture part " + normalized;
        return false;
    }

    mz_zip_archive_file_stat stat;
    if (!mz_zip_reader_file_stat(&archive, index, &stat) || stat.m_uncomp_size == 0 ||
        stat.m_uncomp_size > max_encoded_texture_bytes ||
        stat.m_uncomp_size > uint64_t(std::numeric_limits<size_t>::max())) {
        error = "invalid standard 3MF texture part size for " + normalized;
        return false;
    }

    encoded.resize(size_t(stat.m_uncomp_size));
    if (!mz_zip_reader_extract_to_mem(&archive, stat.m_file_index, encoded.data(), encoded.size(), 0)) {
        encoded.clear();
        error = "unable to extract standard 3MF texture part " + normalized;
        return false;
    }
    return true;
}

static bool decode_3mf_png_texture(const std::vector<uint8_t> &encoded, RgbaRaster &out,
                                   std::string &error)
{
    constexpr size_t max_decoded_texture_bytes = size_t(512) * 1024u * 1024u;
    out = RgbaRaster();
    if (encoded.empty()) {
        error = "empty standard 3MF PNG texture";
        return false;
    }

    png_image image {};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, encoded.data(), encoded.size())) {
        error = "unable to read standard 3MF PNG texture header";
        png_image_free(&image);
        return false;
    }

    const bool source_has_alpha = (image.format & PNG_FORMAT_FLAG_ALPHA) != 0;
    const uint32_t width = image.width;
    const uint32_t height = image.height;
    if (width == 0 || height == 0 || width > uint32_t(std::numeric_limits<int>::max()) ||
        height > uint32_t(std::numeric_limits<int>::max()) ||
        size_t(width) > std::numeric_limits<size_t>::max() / size_t(height) ||
        size_t(width) * size_t(height) > max_decoded_texture_bytes / 4u) {
        error = "standard 3MF PNG texture dimensions are invalid or too large";
        png_image_free(&image);
        return false;
    }

    image.format = PNG_FORMAT_RGBA;
    std::vector<uint8_t> pixels(size_t(width) * size_t(height) * 4u);
    if (!png_image_finish_read(&image, nullptr, pixels.data(), 0, nullptr)) {
        error = "unable to decode standard 3MF PNG texture";
        png_image_free(&image);
        return false;
    }
    png_image_free(&image);

    out.width = width;
    out.height = height;
    out.alpha_mode = source_has_alpha ? RgbaRasterAlphaMode::Straight : RgbaRasterAlphaMode::Opaque;
    out.pixels_rgba = std::move(pixels);
    if (!out.valid()) {
        error = "decoded standard 3MF PNG texture is invalid";
        out = RgbaRaster();
        return false;
    }
    return true;
}

static bool has_valid_image_texture_payload(const ModelVolume &volume)
{
    const ImageTextureData *texture = volume.surface_color_data.image_texture();
    return texture != nullptr &&
           volume.surface_color_data.source_kind() == SurfaceColorSourceKind::ImageTexture &&
           volume.surface_color_data.validate_for_mesh(volume.mesh().its) == SurfaceColorValidationStatus::Valid &&
           texture->image.width <= uint32_t(std::numeric_limits<int>::max()) &&
           texture->image.height <= uint32_t(std::numeric_limits<int>::max());
}

static std::string image_texture_part_path(const Model &model, const ModelObject &object,
                                           const size_t volume_index)
{
    size_t object_index = 0;
    for (; object_index < model.objects.size(); ++object_index) {
        if (model.objects[object_index] == &object)
            break;
    }
    return (boost::format("3D/Texture/image_texture_%1%_%2%.png") %
            (object_index + 1) % (volume_index + 1)).str();
}

static std::string raw_atlas_part_path(const Model &model, const ModelObject &object,
                                      const size_t volume_index)
{
    size_t object_index = 0;
    for (; object_index < model.objects.size(); ++object_index)
        if (model.objects[object_index] == &object)
            break;
    return (boost::format("3D/Texture/raw_atlas_%1%_%2%.bin") %
            (object_index + 1) % (volume_index + 1)).str();
}

static bool has_valid_raw_atlas_payload(const ModelVolume &volume)
{
    return volume.surface_color_data.raw_atlas() != nullptr &&
           volume.surface_color_data.validate_for_mesh(volume.mesh().its) == SurfaceColorValidationStatus::Valid;
}

static std::string model_relationships_part_path(const std::string &model_part_path)
{
    const boost::filesystem::path model_path(model_part_path);
    return (model_path.parent_path() / "_rels" /
            boost::filesystem::path(model_path.filename().string() + ".rels")).generic_string();
}

struct Creality3MFConfigInfo
{
    bool        has_config { false };
    bool        is_creality { false };
    bool        is_makenow { false };
    std::string app_version;
};

static std::string creality_config_metadata_attr(const std::string &tag, const char *attr)
{
    std::regex  attr_re(std::string("\\b") + attr + "\\s*=\\s*\"([^\"]*)\"", std::regex_constants::icase);
    std::smatch match;
    return std::regex_search(tag, match, attr_re) ? xml_unescape(match[1].str()) : std::string();
}

static std::string creality_config_metadata_value(const std::string &xml, const std::string &key)
{
    const std::regex tag_re(R"(<\s*metadata\b[^>]*>)", std::regex_constants::icase);
    for (std::sregex_iterator it(xml.begin(), xml.end(), tag_re), end; it != end; ++it) {
        const std::string tag = it->str();
        if (creality_config_metadata_attr(tag, KEY_ATTR) == key)
            return creality_config_metadata_attr(tag, VALUE_ATTR);
    }
    return {};
}

static bool parse_major_minor_version(const std::string &version, int &major, int &minor)
{
    major = 0;
    minor = 0;
    const std::regex number_re(R"((\d+))");
    std::sregex_iterator it(version.begin(), version.end(), number_re), end;
    if (it == end)
        return false;
    try {
        major = std::stoi((*it)[1].str());
        if (++it != end)
            minor = std::stoi((*it)[1].str());
    } catch (...) {
        return false;
    }
    return true;
}

static bool creality_app_version_less_than(const std::string &version, int min_major, int min_minor)
{
    int major = 0;
    int minor = 0;
    if (!parse_major_minor_version(version, major, minor))
        return true;
    return major < min_major || (major == min_major && minor < min_minor);
}

static Creality3MFConfigInfo parse_creality_3mf_config(const std::string &xml)
{
    Creality3MFConfigInfo info;
    info.has_config  = true;
    info.app_version = creality_config_metadata_value(xml, "AppVersion");

    const std::string company     = creality_config_metadata_value(xml, "Company");
    const std::string application = creality_config_metadata_value(xml, "Application");
    info.is_makenow = boost::algorithm::iequals(application, "MakeNow");
    info.is_creality = boost::algorithm::iequals(company, std::string(SLIC3R_APP_KEY)) ||
                       boost::algorithm::iequals(application, appName3mf) ||
                       info.is_makenow ||
                       boost::algorithm::istarts_with(application, "Creality_Print");
    return info;
}

static Creality3MFConfigInfo read_creality_3mf_config_from_archive(mz_zip_archive &archive)
{
    Creality3MFConfigInfo info;
    int index = ThreeMFArchive::locate_part(archive, CREALITY_CONFIG_FILE);
    if (index < 0)
        return info;

    info.has_config = true;
    mz_zip_archive_file_stat stat;
    if (!mz_zip_reader_file_stat(&archive, index, &stat) || stat.m_uncomp_size == 0 || stat.m_uncomp_size > 1024 * 1024)
        return info;

    std::string xml(static_cast<size_t>(stat.m_uncomp_size), '\0');
    if (!mz_zip_reader_extract_to_mem(&archive, stat.m_file_index, (void *) xml.data(), xml.size(), 0))
        return info;
    return parse_creality_3mf_config(xml);
}

static bool is_creality_print_73(const Creality3MFConfigInfo &info, const ModelInfo &model_info)
{
    // A re-saved 8.0 project must never be migrated, even with stale metadata.
    const auto application = model_info.metadata_items.find(BBL_APPLICATION_TAG);
    if (application != model_info.metadata_items.end() &&
        !boost::starts_with(application->second, "Creality_Print V7.3."))
        return false;
    if (info.is_makenow)
        return false;
    if (!info.app_version.empty())
        return info.is_creality && boost::starts_with(info.app_version, "7.3.");
    return application != model_info.metadata_items.end();
}

// 7.3 ModelObject::split stores the original part offset for the exploded
// view. The part at the parent origin has a zero offset, just like an
// independent import. Only retain it when a sibling corroborates the pose.
static bool is_73_split_center(const ModelInstance &candidate, const ModelInstance &sibling)
{
    const ModelObject &object = *candidate.get_object();
    const ModelObject &other = *sibling.get_object();
    if (&object == &other || object.volumes.size() != 1 || other.volumes.size() != 1)
        return false;

    const ModelVolume &part = *object.volumes.front();
    const ModelVolume &peer = *other.volumes.front();
    // Splitting clears source data. Reopening and saving again can populate
    // it with the 3MF path. Splitting a multi-part object keeps each part name.
    if (!part.source.input_file.empty() && !boost::algorithm::iends_with(part.source.input_file, ".3mf"))
        return false;
    const bool named_parts = object.name == part.name && other.name == peer.name &&
                             part.source.input_file == peer.source.input_file;
    if (part.name != peer.name && !named_parts)
        return false;

    const Transform3d &pose = sibling.get_assemble_transformation().get_matrix();
    const Transform3d &center = candidate.get_assemble_transformation().get_matrix();
    if (!center.linear().isApprox(pose.linear(), EPSILON))
        return false;
    // The prepare pose may have changed since splitting. Check the original
    // unrotated offset as well as the transformed offset from ModelObject::split.
    const Vec3d delta = pose.translation() - center.translation();
    const Vec3d offset = sibling.get_offset_to_assembly();
    return (delta - offset).isZero(EPSILON) ||
           (delta - pose.linear() * sibling.get_matrix().linear() * offset).isZero(EPSILON);
}

static void migrate_creality_73_assembly(Model &model)
{
    std::vector<const ModelInstance *> split_parts;
    std::vector<ModelInstance *> candidates;
    for (ModelObject *object : model.objects) {
        for (ModelInstance *instance : object->instances) {
            if (!instance->is_assemble_initialized())
                continue;
            if (instance->get_offset_to_assembly().isZero(EPSILON))
                candidates.push_back(instance);
            else
                split_parts.push_back(instance);
        }
    }

    // Clear all legacy default poses before computing any bounds. This also
    // reserves space for split groups that occur later in the build list.
    for (ModelInstance *instance : candidates) {
        const auto sibling = [instance](const ModelInstance *part) { return is_73_split_center(*instance, *part); };
        if (std::none_of(split_parts.begin(), split_parts.end(), sibling))
            instance->reset_assemble_transformation();
    }
    for (ModelObject *object : model.objects)
        model.set_assembly_pos(object);
}

// 7.3 selected automatic model flushing with the tower and the manual model
// receivers off. Require its linked Locked Zag process, not just a disabled tower.
static bool is_73_automatic_flush_process(const DynamicPrintConfig &config)
{
    for (const char *key : {"enable_prime_tower", "flush_into_skeleton", "flush_into_solid_skeleton",
                            "flush_into_infill", "flush_into_objects", "spiral_mode"})
        if (!config.has(key) || config.opt_bool(key))
            return false;
    return config.has("prime_tower_toolchange_at_start") && config.opt_bool("prime_tower_toolchange_at_start") &&
           config.has("print_sequence") && config.opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByLayer &&
           config.has("timelapse_type") && config.opt_enum<TimelapseType>("timelapse_type") == tlClose &&
           config.has("sparse_infill_pattern") && config.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag;
}

static bool has_local_flush_options(const DynamicPrintConfig &config)
{
    for (const char *key : {"enable_prime_tower", "flush_into_skeleton", "flush_into_solid_skeleton",
                            "flush_into_infill", "flush_into_objects", "exclude_object", "print_sequence", "spiral_mode"})
        if (config.has(key))
            return true;
    return false;
}

static bool is_73_multicolor_plate(const DynamicPrintConfig &config, const std::set<int> &filaments)
{
    const auto *soluble = config.option<ConfigOptionBools>("filament_soluble");
    const auto *support = config.option<ConfigOptionBools>("filament_is_support");
    if (filaments.size() < 2 || !soluble || !support)
        return false;
    for (int id : filaments)
        if (id <= 0 || size_t(id) > soluble->size() || size_t(id) > support->size() ||
            soluble->get_at(id - 1) || support->get_at(id - 1))
            return false;
    return true;
}

static void migrate_73_automatic_flush(DynamicPrintConfig &config, LegacyProjectRecovery &recovery)
{
    // The preset merge restores unmarked fields from the installed process.
    auto &changes = config.option<ConfigOptionStrings>("different_settings_to_system", true)->values;
    if (changes.empty())
        changes.emplace_back();
    std::vector<std::string> keys;
    if (!changes.front().empty() && !unescape_strings_cstyle(changes.front(), keys))
        return;
    recovery.object_exclusion_disabled_for_flush = config.has("exclude_object") && config.opt_bool("exclude_object");
    config.set_key_value("exclude_object", new ConfigOptionBool(false));
    config.set_key_value("flush_into_skeleton", new ConfigOptionBool(true));
    for (const char *key : {"enable_prime_tower", "flush_into_skeleton", "flush_into_infill", "exclude_object",
                            "sparse_infill_pattern", "bottom_fill_flush_layers", "top_fill_flush_layers",
                            "skeleton_flush_slowdown_speed"})
        if (config.has(key) && std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.emplace_back(key);
    changes.front() = escape_strings_cstyle(keys);
    BOOST_LOG_TRIVIAL(info) << "3mf: restored 7.3 automatic skeleton flushing, object exclusion disabled";
}

static bool should_migrate_legacy_role_filament_defaults(const Creality3MFConfigInfo &info)
{
    if (!info.has_config || !info.is_creality)
        return true;
    if (info.is_makenow)
        return true;
    return creality_app_version_less_than(info.app_version, 7, 2);
}

static constexpr bool ENABLE_LEGACY_ROLE_FILAMENT_MIGRATION = true;

static bool has_legacy_role_filament_defaults(const DynamicPrintConfig &config)
{
    const auto *wall   = config.option<ConfigOptionInt>("wall_filament");
    const auto *sparse = config.option<ConfigOptionInt>("sparse_infill_filament");
    const auto *solid  = config.option<ConfigOptionInt>("solid_infill_filament");
    return wall != nullptr && sparse != nullptr && solid != nullptr &&
           wall->value == 1 && sparse->value == 1 && solid->value == 1;
}

static bool migrate_legacy_role_filament_defaults(DynamicPrintConfig &config)
{
    if (!has_legacy_role_filament_defaults(config))
        return false;
    config.set_key_value("wall_filament", new ConfigOptionInt(0));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(0));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(0));
    return true;
}

static bool migrate_legacy_role_filament_defaults(ModelConfig &config)
{
    if (!has_legacy_role_filament_defaults(config.get()))
        return false;
    config.set_key_value("wall_filament", new ConfigOptionInt(0));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(0));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(0));
    return true;
}

static size_t migrate_legacy_role_filament_defaults(Model &model)
{
    size_t migrated = 0;
    for (ModelObject *object : model.objects) {
        if (migrate_legacy_role_filament_defaults(object->config))
            ++migrated;
        for (auto &range_config : object->layer_config_ranges)
            if (migrate_legacy_role_filament_defaults(range_config.second))
                ++migrated;
        for (ModelVolume *volume : object->volumes)
            if (migrate_legacy_role_filament_defaults(volume->config))
                ++migrated;
    }
    return migrated;
}

// Local type tables may contain nil even when the global option is non-nullable.
// Recreate that local representation before parsing; never substitute nil with a default.
template<class LocalConfig>
static void load_local_parameter(LocalConfig &config, const std::string &key, const std::string &value,
                                 ConfigSubstitutionContext &substitutions, std::optional<LegacyProjectRecovery> &recovery,
                                 const DynamicPrintConfig *object_defaults = nullptr)
{
    // Only the legacy object importer copied a global value for a leading nil.
    // Recoverable local settings must remain absent when their own value is invalid.
    if (object_defaults && value.compare(0, 4, "nil,") == 0 && !print_options_with_variant.count(key) &&
        (!recovery || !can_recover_legacy_project_setting(key))) {
        if (const auto *fallback = object_defaults->optptr(key)) {
            config.set_deserialize(key, fallback->serialize(), substitutions);
            return;
        }
    }
    if (recovery) {
        DynamicPrintConfig parsed;
        if (read_legacy_project_setting(parsed, key, value, substitutions, *recovery, true))
            for (const std::string &name : parsed.keys())
                config.set_key_value(name, parsed.option(name)->clone());
        return;
    }
    if (print_options_with_variant.count(key) != 0) {
        std::vector<std::string> entries;
        boost::split(entries, value, boost::is_any_of(","));
        if (std::any_of(entries.begin(), entries.end(), [](const std::string &entry) {
                return boost::trim_copy(entry) == "nil";
            })) {
            const ConfigOptionDef *definition = print_config_def.get(key);
            if (definition == nullptr)
                throw ConfigurationError("Unknown local nozzle parameter: " + key);
            auto option = make_nil_local_process_parameter(definition->type, entries.size());
            if (!option->deserialize(value))
                throw ConfigurationError("Invalid local nozzle parameter: " + key);
            config.set_key_value(key, option.release());
            return;
        }
    }
    config.set_deserialize(key, value, substitutions);
}

// Keep source logical/physical numbering outside the target configuration.
static std::shared_ptr<const SourceNozzleInventory> read_source_nozzle_inventory(const nlohmann::json &metadata)
{
    auto numbers = [&](const char *key) {
        std::vector<double> values;
        const auto items = metadata.find(key);
        if (items != metadata.end() && items->is_array())
            for (const auto &item : *items) {
                double value = -1;
                if (item.is_number())
                    value = item.get<double>();
                else if (item.is_string()) {
                    std::istringstream stream(item.get<std::string>());
                    stream.imbue(std::locale::classic());
                    if (!(stream >> value) || !stream.eof())
                        value = -1;
                }
                values.push_back(std::isfinite(value) ? value : -1);
            }
        return values;
    };
    auto inventory = std::make_shared<SourceNozzleInventory>();
    // These source flags remain only when conversion could not preserve the palette indices.
    const auto flags = numbers("filament_is_mixed");
    for (size_t i = 0; i < flags.size(); ++i)
        if (flags[i] == 1.)
            inventory->untranslated_mixed_slots.push_back(i);
    if (!metadata.contains("physical_extruder_map") && !metadata.contains("extruder_nozzle_diameter"))
        return inventory->untranslated_mixed_slots.empty() ? nullptr : inventory;
    const auto logical_to_physical = numbers("physical_extruder_map");
    const auto counts = numbers("extruder_nozzle_count");
    const auto diameters = numbers("extruder_nozzle_diameter");
    std::vector<double> by_physical;
    if (counts.empty() && diameters.empty()) {
        // Older two-extruder files have no rack inventory. Only a single shared diameter is unambiguous.
        const auto original = numbers("nozzle_diameter");
        if (!original.empty() && original.front() > 0. && std::all_of(original.begin(), original.end(),
                [&](double d) { return std::abs(d - original.front()) < EPSILON; }))
            inventory->logical_diameters.assign(std::max<size_t>(1, logical_to_physical.size()), original.front());
        return inventory;
    }
    size_t start = 0;
    for (double count : counts) {
        if (count < 0 || count > double(diameters.size() - start) || std::floor(count) != count)
            return inventory;
        const size_t end = start + size_t(count);
        const bool uniform = end > start && std::all_of(diameters.begin() + start, diameters.begin() + end,
            [&](double d) { return d > 0. && std::abs(d - diameters[start]) < EPSILON; });
        by_physical.push_back(uniform ? diameters[start] : 0.);
        start = end;
    }
    if (start != diameters.size())
        return inventory;
    for (double physical : logical_to_physical)
        inventory->logical_diameters.push_back(physical >= 0 && physical < by_physical.size() && std::floor(physical) == physical
            ? by_physical[size_t(physical)] : 0.);
    if (logical_to_physical.size() == 1 && counts.size() == 1) {
        // The single-extruder toolchanger saves zero-based hotend IDs. With gaps in the
        // inventory, some versions number the list differently: leave those slots unresolved.
        const auto installed = numbers("extruder_nozzle_slot");
        if (installed.size() == diameters.size()) {
            const auto filaments = numbers("filament_nozzle_map");
            for (double slot : filaments)
                inventory->filament_diameters.push_back(slot >= 0 && slot < installed.size() && std::floor(slot) == slot &&
                    installed[size_t(slot)] == slot ? diameters[size_t(slot)] : 0.);
        }
    }
    return inventory;
}

static bool has_nozzle_type_json_parameters(const nlohmann::json &metadata)
{
    if (!metadata.is_object())
        return false;
    for (const char *key : {"printer_nozzle_types", "print_nozzle_types", "filament_nozzle_types"}) {
        const auto types = metadata.find(key);
        if (types != metadata.end() && (!types->is_array() || !types->empty()))
            return true;
    }
    return false;
}

// Helper function to get physical filament count from project config
size_t physical_filament_count_from_project_config(const DynamicPrintConfig &config)
{
    if (const auto *opt = config.option<ConfigOptionStrings>("filament_colour"); opt != nullptr && !opt->values.empty())
        return opt->values.size();
    if (const auto *opt = config.option<ConfigOptionStrings>("filament_settings_id"); opt != nullptr && !opt->values.empty())
        return opt->values.size();
    if (const auto *opt = config.option<ConfigOptionStrings>("filament_ids"); opt != nullptr && !opt->values.empty())
        return opt->values.size();
    if (const auto *opt = config.option<ConfigOptionStrings>("default_filament_colour"); opt != nullptr && !opt->values.empty())
        return opt->values.size();
    if (const auto *opt = config.option<ConfigOptionFloats>("nozzle_diameter"); opt != nullptr && !opt->values.empty())
        return opt->values.size();
    return 0;
}

// Constraints are indexed by real filaments, never by physical nozzle or variant rows.
static void validate_project_filament_constraints(const DynamicPrintConfig &config)
{
    size_t filament_count = 0;
    for (const char *key : {"filament_colour", "filament_settings_id", "filament_ids", "default_filament_colour"}) {
        if (const auto *values = config.option<ConfigOptionStrings>(key); values != nullptr && !values->values.empty()) {
            filament_count = values->size();
            break;
        }
    }
    validate_filament_constraint_cardinality(config, filament_count);
}

static size_t nozzle_count_from_project_config(const DynamicPrintConfig &config)
{
    const auto *opt = config.option<ConfigOptionFloats>("nozzle_diameter");
    return opt != nullptr ? opt->values.size() : 0;
}

static std::string validate_project_filament_mapping(const DynamicPrintConfig &config, bool editable_project = false)
{
    if (Preset::printer_technology(config) != ptFFF)
        return {};
    if (!config.has("filament_map_mode") || !config.has("filament_map"))
        return "Project filament nozzle mapping fields are incomplete.";

    const auto *filament_map = config.option<ConfigOptionInts>("filament_map");
    if (filament_map == nullptr)
        return "Project filament nozzle mapping has an invalid value type.";

    const size_t count = physical_filament_count_from_project_config(config);
    const size_t nozzles = nozzle_count_from_project_config(config);
    const auto *mode = config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode");
    // A typed, editable project can persist a pending assignment. Printing and G-code-only packages
    // still require a complete mapping, and invalid nonzero assignments are rejected everywhere.
    if (editable_project && has_nozzle_type_parameters(config) && mode && mode->value == fmmManual &&
        nozzles > 0 && filament_map->size() == count && std::all_of(filament_map->values.begin(), filament_map->values.end(),
            [nozzles](int nozzle) { return nozzle >= 0 && size_t(nozzle) <= nozzles; }))
        return {};
    return validate_complete_filament_map(filament_map->values, count, nozzles);
}

// Recover only the editable K3 assignment, after the two identity tables
// have been read. A malformed cell must not shift the remaining filaments.
static void read_legacy_k3_mapping(const nlohmann::json &metadata, DynamicPrintConfig &config,
                                   LegacyProjectRecovery &recovery)
{
    const auto mode = metadata.find("filament_map_mode");
    if (mode != metadata.end()) {
        ConfigOptionEnum<FilamentMapMode> parsed(fmmManual);
        if (!mode->is_string() || !parsed.deserialize(mode->get<std::string>())) {
            recovery.skip("filament_map_mode");
            parsed.value = fmmManual;
        }
        config.set_key_value("filament_map_mode", parsed.clone());
    }
    const auto saved = metadata.find("filament_map");
    const size_t count = physical_filament_count_from_project_config(config);
    const size_t heads = nozzle_count_from_project_config(config);
    const auto *names = config.option<ConfigOptionStrings>("filament_settings_id");
    if (!count || !heads || !names || names->size() != count)
        throw ConfigurationError("Cannot resolve legacy K3 filament or nozzle identities");

    std::vector<std::string> cells;
    if (saved == metadata.end()) {
        recover_legacy_k3_filament_map(config, {}, recovery);
        return;
    }
    if (saved->is_array()) {
        for (const auto &cell : *saved)
            cells.emplace_back(cell.is_string() ? cell.get<std::string>() : cell.is_number_integer() ? cell.dump() : "");
    } else if (saved->is_string()) {
        const auto text = saved->get<std::string>();
        if (!text.empty())
            boost::split(cells, text, boost::is_any_of(","));
    } else {
        cells.emplace_back(); // Treat a malformed table separately from an omitted assignment.
    }
    recover_legacy_k3_filament_map(config, cells, recovery);
}

static bool prepare_project_filament_mapping_after_load(DynamicPrintConfig &config,
                                                        bool &migrated,
                                                        std::string &error)
{
    migrated = false;
    error.clear();
    if (Preset::printer_technology(config) != ptFFF)
        return true;

    const bool has_mode = config.has("filament_map_mode");
    const bool has_map  = config.has("filament_map");
    const size_t filament_count = physical_filament_count_from_project_config(config);
    const size_t nozzle_count   = nozzle_count_from_project_config(config);

    // Missing assignments are resolved by the normal pre-slice flow, when
    // plate usage is known and a manual choice can be requested from the user.
    if (!has_mode) {
        config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmAutoForSaving));
        migrated = true;
    }
    if (!has_map) {
        config.set_key_value("filament_map", new ConfigOptionInts());
        migrated = true;
    }
    const auto *saved_map = config.option<ConfigOptionInts>("filament_map");
    if (saved_map == nullptr) {
        error = "Project filament nozzle mapping has an invalid value type.";
        return false;
    }
    if (saved_map->values.size() > filament_count ||
        std::any_of(saved_map->values.begin(), saved_map->values.end(), [nozzle_count](int nozzle) {
            return nozzle < 0 || size_t(nozzle) > nozzle_count;
        })) {
        error = validate_complete_filament_map(saved_map->values, filament_count, nozzle_count);
        return false;
    }

    const std::vector<int> filament_map = config.option<ConfigOptionInts>("filament_map")->values;
    config.set_key_value("filament_map_2", new ConfigOptionInts(build_filament_map_2(filament_map)));

    std::vector<int> volume_map(filament_count, 0);
    if (const auto *saved_volume_map = config.option<ConfigOptionInts>("filament_volume_map"); saved_volume_map != nullptr) {
        const size_t copy_count = std::min(saved_volume_map->values.size(), volume_map.size());
        std::copy_n(saved_volume_map->values.begin(), copy_count, volume_map.begin());
    }
    config.set_key_value("filament_volume_map", new ConfigOptionInts(std::move(volume_map)));
    return true;
}

struct ProjectFilamentIdInfo
{
    int                       max_filament_id {std::numeric_limits<int>::max()};
    int                       max_sequence_id {0};
    bool                      preserve_runtime_references {false};
    std::vector<unsigned int> legacy_id_remap;
};

// Build the current explicit mixed/Texture ID range and a compatibility map
// for projects created while all physical-filament pairs were generated first.
static ProjectFilamentIdInfo filament_id_info_from_project_config(const DynamicPrintConfig &config)
{
    ProjectFilamentIdInfo info;
    const size_t physical_count = physical_filament_count_from_project_config(config);
    if (physical_count == 0) {
        const auto *texture_defs_opt =
            config.option<ConfigOptionString>("texture_mapping_definitions");
        info.preserve_runtime_references =
            texture_defs_opt != nullptr && !texture_defs_opt->value.empty();
        return info;
    }

    std::vector<std::string> physical_colors;
    if (const auto *opt = config.option<ConfigOptionStrings>("filament_colour"); opt != nullptr)
        physical_colors = opt->values;
    else if (const auto *opt = config.option<ConfigOptionStrings>("default_filament_colour"); opt != nullptr)
        physical_colors = opt->values;
    if (physical_colors.size() < physical_count)
        physical_colors.resize(physical_count, "#FFFFFF");
    else if (physical_colors.size() > physical_count)
        physical_colors.resize(physical_count);

    MixedFilamentManager current_mixed;
    if (const auto *mixed_defs_opt = config.option<ConfigOptionString>("mixed_filament_definitions");
        mixed_defs_opt != nullptr && !mixed_defs_opt->value.empty())
        current_mixed.load_custom_entries(mixed_defs_opt->value, physical_colors);

    TextureMappingManager texture_mapping;
    const auto *texture_defs_opt =
        config.option<ConfigOptionString>("texture_mapping_definitions");
    texture_mapping.load_definitions(
        texture_defs_opt == nullptr ? std::string() : texture_defs_opt->value,
        texture_mapping_id_context(physical_count, current_mixed));
    const std::optional<size_t> current_total =
        texture_mapping.persisted_reference_channel_limit();

    // A protected/future document or a non-executable layout has an unknown
    // runtime namespace. Do not migrate, clamp, or normalize any references;
    // preserving them is required for a lossless save by a future reader.
    if (!current_total || *current_total > size_t(std::numeric_limits<int>::max())) {
        info.preserve_runtime_references = true;
        return info;
    }
    info.max_filament_id = int(*current_total);
    info.max_sequence_id = int(physical_count + current_mixed.virtual_count());

    // Legacy virtual IDs followed all n*(n-1)/2 automatically generated pairs.
    // Current virtual IDs enumerate all allocated entries, including incomplete
    // rows that retain their slots, followed by Texture slots. Every currently
    // valid ID stays identity-mapped when a facet table also contains a uniquely
    // recognizable legacy ID; only legacy IDs above the current range migrate.
    const size_t legacy_auto_count = physical_count * (physical_count - 1) / 2;
    const size_t legacy_total      = physical_count + legacy_auto_count + current_mixed.virtual_count();
    info.legacy_id_remap.assign(std::max(legacy_total, *current_total), 0);
    for (size_t id = 1; id <= *current_total; ++id)
        info.legacy_id_remap[id - 1] = unsigned(id);

    size_t slot_idx = 0;
    for (const MixedFilament &mixed : current_mixed.mixed_filaments()) {
        if (!mixed.occupies_virtual_slot())
            continue;
        const size_t old_id = physical_count + legacy_auto_count + slot_idx + 1;
        const size_t new_id = physical_count + slot_idx + 1;
        if (old_id > *current_total)
            info.legacy_id_remap[old_id - 1] = unsigned(new_id);
        ++slot_idx;
    }

    return info;
}

static int remap_legacy_filament_id(int id, const ProjectFilamentIdInfo &info)
{
    if (id <= 0 || id <= info.max_filament_id)
        return id;
    if (size_t(id) > info.legacy_id_remap.size())
        return 0;
    return int(info.legacy_id_remap[id - 1]);
}

static bool model_uses_mappable_legacy_filament_ids(const Model &model, const ProjectFilamentIdInfo &info)
{
    auto config_uses_legacy_id = [&info](const ModelConfig &config) {
        if (!config.has("extruder"))
            return false;
        const int id = config.extruder();
        return id > info.max_filament_id && remap_legacy_filament_id(id, info) > 0;
    };

    for (const ModelObject *object : model.objects) {
        if (config_uses_legacy_id(object->config))
            return true;
        for (const auto &range : object->layer_config_ranges)
            if (config_uses_legacy_id(range.second))
                return true;
        for (const ModelVolume *volume : object->volumes) {
            if (config_uses_legacy_id(volume->config))
                return true;
            const auto &used_states = volume->mmu_segmentation_facets.get_data().used_states;
            const size_t end = std::min(used_states.size(), info.legacy_id_remap.size() + 1);
            for (size_t id = size_t(info.max_filament_id) + 1; id < end; ++id)
                if (used_states[id] && info.legacy_id_remap[id - 1] != 0)
                    return true;
        }
    }
    return false;
}

static void remap_legacy_filament_ids(Model &model, const ProjectFilamentIdInfo &info)
{
    auto remap_config = [&info](ModelConfig &config, bool inherit_on_missing) {
        if (config.has("extruder")) {
            const int old_id = config.extruder();
            if (old_id > info.max_filament_id) {
                const int new_id = remap_legacy_filament_id(old_id, info);
                config.set("extruder", new_id == 0 && inherit_on_missing ? 0 : new_id);
            }
        }
    };

    for (ModelObject *object : model.objects) {
        remap_config(object->config, false);
        for (auto &range : object->layer_config_ranges)
            remap_config(range.second, true);
        for (ModelVolume *volume : object->volumes) {
            remap_config(volume->config, false);
            if (volume->is_model_part())
                volume->remap_mmu_painting_states(info.legacy_id_remap);
        }
    }
}

// Pre-8 Creality projects could retain layer changes after a filament was removed.
static void repair_legacy_layer_changes(Model &model, const ProjectFilamentIdInfo &ids)
{
    if (!model.model_info)
        return;
    const auto &metadata = model.model_info->metadata_items;
    const auto app = metadata.find(BBL_APPLICATION_TAG);
    if (app == metadata.end() || !boost::starts_with(app->second, "Creality_Print V"))
        return;

    for (auto &plate : model.plates_custom_gcodes) {
        auto &events = plate.second.gcodes;
        for (auto it = events.begin(); it != events.end();) {
            if ((it->type == CustomGCode::ToolChange || it->type == CustomGCode::ColorChange) &&
                it->extruder > ids.max_filament_id) {
                const int mapped = remap_legacy_filament_id(it->extruder, ids);
                if (it->type == CustomGCode::ToolChange && mapped > 0)
                    it->extruder = mapped;
                else {
                    BOOST_LOG_TRIVIAL(warning) << "3mf import: removed stale filament " << it->extruder
                                               << " change on plate " << plate.first + 1 << " at Z=" << it->print_z;
                    it = events.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }
}

// Old projects may still list a removed spool in the ordering hints. Never
// change model assignments, layer bounds or the automatic order sentinel.
static void repair_legacy_print_sequences(DynamicPrintConfig &config, int limit)
{
    if (limit <= 0)
        return;
    const auto stale = [limit](int id) { return id > limit; };
    if (auto *first = config.option<ConfigOptionInts>(FIRST_LAYER_PRINT_SEQUENCE_ATTR)) {
        auto &ids = first->values;
        if (!ids.empty()) {
            ids.erase(std::remove_if(ids.begin(), ids.end(), stale), ids.end());
            if (ids.empty())
                ids.push_back(0);
        }
    }

    auto *other = config.option<ConfigOptionInts>(OTHER_LAYERS_PRINT_SEQUENCE_ATTR);
    const auto *count = config.option<ConfigOptionInt>(OTHER_LAYERS_PRINT_SEQUENCE_NUMS_ATTR);
    if (!other || !count || count->value <= 0 || other->values.size() % count->value != 0)
        return;
    const auto &values = other->values;
    const size_t width = values.size() / count->value;
    if (width <= 2)
        return;

    std::vector<int> repaired;
    repaired.reserve(values.size());
    size_t new_width = 0;
    for (size_t pos = 0; pos < values.size(); pos += width) {
        const size_t start = repaired.size();
        repaired.push_back(values[pos]);
        repaired.push_back(values[pos + 1]);
        std::remove_copy_if(values.begin() + pos + 2, values.begin() + pos + width, std::back_inserter(repaired), stale);
        if (repaired.size() == start + 2)
            repaired.push_back(0);
        // The flat format requires equal widths. Match the GUI remapper's
        // automatic fallback instead of interpreting IDs as layer bounds.
        if (pos && repaired.size() - start != new_width) {
            config.erase(OTHER_LAYERS_PRINT_SEQUENCE_ATTR);
            config.erase(OTHER_LAYERS_PRINT_SEQUENCE_NUMS_ATTR);
            return;
        }
        new_width = repaired.size() - start;
    }
    other->values = std::move(repaired);
}

// CP 5.x stored the same option in several places. A stale process override
// can shadow the complete single-nozzle matrix in the machine settings.
static void recover_legacy_flush_matrix(DynamicPrintConfig &config, const nlohmann::json &source)
{
    auto *matrix = config.option<ConfigOptionFloats>("flush_volumes_matrix");
    const auto *nozzles = config.option<ConfigOptionFloats>("nozzle_diameter");
    const size_t slots = physical_filament_count_from_project_config(config);
    if (!matrix || !nozzles || nozzles->size() != 1 || slots < 2 || matrix->size() >= slots * slots)
        return;

    for (const char *path : {"/machine/different_settings_to_factory/flush_volumes_matrix", "/flush_volumes_matrix"}) {
        const nlohmann::json::json_pointer key(path);
        if (!source.contains(key) || !source.at(key).is_string())
            continue;
        const auto &text = source.at(key).get_ref<const std::string &>();
        if (std::count(text.begin(), text.end(), ',') != slots * slots - 1)
            continue;
        std::istringstream input(text);
        std::vector<double> candidate;
        std::string cell;
        while (std::getline(input, cell, ',')) {
            boost::trim(cell);
            double value;
            const char *end = cell.data() + cell.size();
            const auto parsed = fast_float::from_chars(cell.data(), end, value);
            if (parsed.ec != std::errc() || parsed.ptr != end || !std::isfinite(value) || value < 0)
                break;
            candidate.push_back(value);
        }
        if (candidate.size() == slots * slots) {
            matrix->values = std::move(candidate);
            return;
        }
    }
}

static bool is_bambu_mixed_slot(const nlohmann::json *flags, const nlohmann::json *components, size_t i)
{
    if (flags && i < flags->size())
        return (*flags)[i] == "1";
    return components && i < components->size() && (*components)[i].is_string() && (*components)[i] != "";
}

ModelOnlyFilamentMap ModelOnlyFilamentMap::from_project_settings(const std::string &settings)
{
    ModelOnlyFilamentMap map;
    const auto json = nlohmann::json::parse(settings, nullptr, false);
    if (!json.is_object())
        return map;

    auto array = [&](const char *key) -> const nlohmann::json * {
        auto it = json.find(key);
        return it != json.end() && it->is_array() ? &*it : nullptr;
    };
    auto definitions = json.find("mixed_filament_definitions");
    if (definitions != json.end() && definitions->is_string() && *definitions != "") {
        // Creality stores only physical slots in the palette. With no usable
        // palette, no source ID is safe to bind to the destination by number.
        size_t count = 0;
        for (const char *key : {"filament_colour", "filament_settings_id", "filament_ids", "default_filament_colour"}) {
            const auto *values = array(key);
            if (values && !values->empty()) {
                count = std::min(values->size(), kMaxTextureMappingRuntimeChannels);
                break;
            }
        }
        map.physical_ids.resize(std::max(size_t(1), count), 0);
        for (size_t i = 0; i < count; ++i)
            map.physical_ids[i] = unsigned(i + 1);
        return map;
    }

    // Bambu includes mixed slots in the palette. Compact physical IDs in
    // source order, even if the mixed slots are interleaved.
    const auto *flags = array("filament_is_mixed");
    const auto *components = array("filament_mixed_components");
    const size_t slots = std::min(kMaxTextureMappingRuntimeChannels,
        std::max(flags ? flags->size() : size_t(0), components ? components->size() : size_t(0)));
    unsigned physical = 0;
    for (size_t i = 0; i < slots; ++i)
        map.physical_ids.push_back(is_bambu_mixed_slot(flags, components, i) ? 0u : ++physical);
    if (physical == slots)
        map.physical_ids.clear();
    return map;
}

ModelOnlyFilamentMap::Result ModelOnlyFilamentMap::apply(Model &model) const
{
    Result result;
    auto resolve = [&](int id, int fallback = 0) {
        if (id <= 0)
            return id;
        if (!physical_ids.empty()) {
            id = size_t(id) <= physical_ids.size() ? int(physical_ids[id - 1]) : 0;
            if (id == 0) {
                result.mixed_removed = true;
                id = fallback;
            }
        }
        result.required_filaments = std::max(result.required_filaments, id);
        return id;
    };
    auto remap_config = [&](ModelConfig &config, const char *key, int fallback = 0) {
        const auto *option = dynamic_cast<const ConfigOptionInt *>(config.option(key));
        if (!option)
            return;
        const int id = resolve(option->value, fallback);
        if (id == option->value)
            return;
        if (id > 0)
            config.set(key, id);
        else
            config.erase(key);
    };

    for (ModelObject *object : model.objects) {
        remap_config(object->config, "extruder", 1);
        for (auto &range : object->layer_config_ranges)
            for (const char *key : {"extruder", "support_filament", "support_interface_filament", "wall_filament",
                                    "sparse_infill_filament", "solid_infill_filament"})
                remap_config(range.second, key);
        for (ModelVolume *volume : object->volumes) {
            remap_config(volume->config, "extruder");
            bool repaint = false;
            for (int id : volume->get_mmu_segmentation_extruders())
                if (resolve(id) != id)
                    repaint = true;
            if (repaint)
                volume->remap_mmu_painting_states(physical_ids);
        }
    }
    return result;
}

// Bambu Studio stores a mixed filament as an extra entry in filament_colour
// alongside parallel string arrays: filament_is_mixed,
// filament_mixed_components, filament_mixed_sublayer_ratios,
// filament_mixed_gradient, filament_mixed_gradient_range,
// filament_mixed_gradient_curve, filament_mixed_gradient_per_part. CrealityPrint
// instead keeps filament_colour for physical filaments only and encodes
// mixed entries as a serialized string in mixed_filament_definitions.
//
// CrealityPrint's PrintConfig does not register the Bambu-private keys, so
// load_from_json silently drops them via handle_legacy() before they reach
// the DynamicPrintConfig. This rewrite therefore runs at the JSON file
// layer, before load_from_json: it parses the raw project_settings.config,
// synthesizes the Creality-format keys, shrinks every parallel filament_*
// string array to drop the mixed slots, then writes the JSON back.
// No-op when the file already has mixed_filament_definitions (Creality
// origin) or has no mixed slots at all.
//
// Bambu->Creality semantic mapping per mixed slot:
//   - Preserve every Bambu mixed slot as a user-custom row in source order.
//   - 2-component static mix (gradient=0): m=Simple, e=0; mix_b_percent is
//     derived from the stored component ratios.
//   - 2-component gradient mix (gradient=1): m=LayerCycle, e=1; convert the
//     ratio range/custom curve, per-part flag and direction into c/p/i.
//   - 3+ component mix: emit with gradient_component_ids (compact digits)
//     and gradient_component_weights ("p1/p2/p3"). a,b are first two IDs.
static void normalize_bambu_mixed_filaments_json_file(const std::string &json_path)
{
    nlohmann::json j;
    try {
        boost::nowide::ifstream ifs(json_path);
        if (!ifs) return;
        ifs >> j;
    } catch (...) {
        return;
    }
    if (!j.is_object()) return;

    if (auto it = j.find("mixed_filament_definitions");
        it != j.end() && it->is_string() && !it->get<std::string>().empty())
        return;

    auto get_string_array = [&](const std::string &key) -> nlohmann::json* {
        auto it = j.find(key);
        if (it == j.end() || !it->is_array()) return nullptr;
        return &(*it);
    };

    nlohmann::json *colour         = get_string_array("filament_colour");
    if (colour == nullptr || colour->size() < 2) return;

    nlohmann::json *is_mixed       = get_string_array("filament_is_mixed");
    nlohmann::json *components     = get_string_array("filament_mixed_components");
    nlohmann::json *ratios         = get_string_array("filament_mixed_sublayer_ratios");
    nlohmann::json *gradient          = get_string_array("filament_mixed_gradient");
    nlohmann::json *gradient_range    = get_string_array("filament_mixed_gradient_range");
    nlohmann::json *gradient_curve    = get_string_array("filament_mixed_gradient_curve");
    nlohmann::json *gradient_per_part = get_string_array("filament_mixed_gradient_per_part");

    auto string_at = [](nlohmann::json *arr, size_t i) -> std::string {
        if (arr == nullptr || i >= arr->size()) return std::string();
        const auto &v = (*arr)[i];
        return v.is_string() ? v.get<std::string>() : std::string();
    };

    std::vector<size_t> mixed_indices;
    for (size_t i = 0; i < colour->size(); ++i)
        if (is_bambu_mixed_slot(is_mixed, components, i)) mixed_indices.push_back(i);
    if (mixed_indices.empty()) return;
    // Native virtual IDs follow the physical palette. If they are interleaved, retain the original
    // colors/IDs for editing and ask for replacement materials instead of shifting painted references.
    const size_t physical_count = colour->size() - mixed_indices.size();
    if (physical_count == 0 || mixed_indices.front() != physical_count)
        return;

    // Validate before removing virtual slots, so a short array cannot appear valid after migration.
    for (const std::string &key : filament_constraint_keys()) {
        if (auto it = j.find(key); it != j.end() && (!it->is_array() || it->size() != colour->size()))
            throw ConfigurationError(key + ": expected one value per saved filament slot (" +
                std::to_string(colour->size()) + ") before mixed-filament migration");
    }

    auto split_csv_uint = [](const std::string &spec, std::vector<unsigned int> &out) {
        out.clear();
        size_t pos = 0;
        while (pos < spec.size()) {
            size_t next = spec.find(',', pos);
            if (next == std::string::npos) next = spec.size();
            try {
                if (next == pos || next + 1 == spec.size() || spec.find_first_not_of("0123456789", pos) < next) {
                    out.clear();
                    return;
                }
                const auto id = std::stoul(spec.substr(pos, next - pos));
                if (id > (std::numeric_limits<unsigned int>::max)()) { out.clear(); return; }
                out.push_back(static_cast<unsigned int>(id));
            } catch (...) { out.clear(); return; }
            pos = next + 1;
        }
    };
    auto split_csv_double = [](const std::string &spec, std::vector<double> &out) {
        out.clear();
        size_t pos = 0;
        while (pos < spec.size()) {
            size_t next = spec.find(',', pos);
            if (next == std::string::npos) next = spec.size();
            try {
                out.push_back(std::stod(spec.substr(pos, next - pos)));
            } catch (...) { out.clear(); return; }
            pos = next + 1;
        }
    };

    auto encode_gradient_curve_for_row = [](const std::string &canonical) {
        std::string encoded;
        encoded.reserve(canonical.size());
        for (char c : canonical) {
            if (c == ',')
                encoded.push_back('<');
            else if (c == ';')
                encoded.push_back('~');
            else
                encoded.push_back(c);
        }
        return encoded;
    };

    std::ostringstream defs;
    uint64_t next_stable_id = 1;
    bool     first_row = true;
    std::set<uint64_t> consumed_pairs;

    auto canonical_pair = [](unsigned int a, unsigned int b) -> uint64_t {
        unsigned int lo = std::min(a, b), hi = std::max(a, b);
        return (uint64_t(lo) << 32) | uint64_t(hi);
    };

    for (size_t idx : mixed_indices) {
        std::vector<unsigned int> comps;
        split_csv_uint(string_at(components, idx), comps);
        if (comps.empty() || std::set<unsigned int>(comps.begin(), comps.end()).size() != comps.size() ||
            std::any_of(comps.begin(), comps.end(), [&](unsigned int id) {
                return id == 0 || id > physical_count || (comps.size() > 2 && id > 9);
            }))
            throw ConfigurationError("Invalid mixed filament components for slot " + std::to_string(idx + 1));
        const unsigned int a = comps[0], b = comps.size() >= 2 ? comps[1] : a;

        std::vector<double> rs;
        split_csv_double(string_at(ratios, idx), rs);

        // 2-component mix_b_percent from r_b/(r_a+r_b)*100.
        int mix_b_percent = a == b ? 0 : 50;
        if (a != b && comps.size() == 2 && rs.size() == 2) {
            double sum = rs[0] + rs[1];
            if (sum > 1e-6)
                mix_b_percent = std::max(0, std::min(100, int(rs[1] / sum * 100.0 + 0.5)));
        }

        // Per-slot gradient flag -> per-row distribution mode and enabled state.
        bool slot_is_gradient = false;
        {
            const std::string g = string_at(gradient, idx);
            if (!g.empty()) {
                try { slot_is_gradient = (std::stoi(g) != 0); } catch (...) {}
            }
        }
        // 3+ component Bambu mixes are encoded through gradient_component_ids/weights.
        // They must not be downgraded to Simple mode, otherwise runtime resolution falls
        // back to component_a/component_b and silently drops the extra colors.
        const int dist_mode = (comps.size() >= 3 || slot_is_gradient) ? 0 /*LayerCycle*/ : 2 /*Simple*/;

        // Bambu stores the first component's start/end ratios here, not layer
        // height bounds. Convert the range (or the custom curve when present)
        // into Creality's per-row gradient curve. A descending range is the
        // normal A->B direction and must not be rejected as an invalid range.
        double gradient_start = kGradientMaxRatio;
        double gradient_end   = kGradientMinRatio;
        bool   has_gradient_range = false;
        {
            std::vector<double> values;
            split_csv_double(string_at(gradient_range, idx), values);
            if (values.size() == 2 && std::isfinite(values[0]) && std::isfinite(values[1])) {
                gradient_start = std::clamp(values[0], 0.0, 1.0);
                gradient_end   = std::clamp(values[1], 0.0, 1.0);
                has_gradient_range = true;
            }
        }

        GradientCurve converted_curve;
        if (slot_is_gradient) {
            std::string curve_spec = string_at(gradient_curve, idx);
            std::replace(curve_spec.begin(), curve_spec.end(), '|', ';');
            // A single Bambu anchor is only a compact linear-range marker;
            // parse_gradient_curve requires at least two real anchors.
            if (curve_spec.find(';') != std::string::npos)
                converted_curve = parse_gradient_curve(curve_spec);
            if (converted_curve.empty() && has_gradient_range) {
                converted_curve.points.push_back({0.0, gradient_start});
                converted_curve.points.push_back({1.0, gradient_end});
            }
        }

        int gradient_direction = 0;
        if (!converted_curve.empty()) {
            gradient_start = converted_curve.points.front().y;
            gradient_end   = converted_curve.points.back().y;
            gradient_direction = gradient_start < gradient_end ? 1 : 0;
        } else if (has_gradient_range) {
            gradient_direction = gradient_start < gradient_end ? 1 : 0;
        }
        const bool per_part_gradient = slot_is_gradient && string_at(gradient_per_part, idx) == "1";
        const std::string encoded_curve =
            encode_gradient_curve_for_row(serialize_gradient_curve(converted_curve));

        // Compact gradient_component_ids + weights for 3+ component mixes.
        std::string g_ids;
        std::string g_weights;
        if (comps.size() >= 3) {
            for (unsigned int c : comps) {
                if (c >= 1 && c <= 9) g_ids.push_back(char('0' + int(c)));
            }
            if (rs.size() == comps.size()) {
                double tot = 0.0;
                for (double r : rs) tot += r;
                if (tot > 1e-6) {
                    std::vector<int> pcts;
                    pcts.reserve(rs.size());
                    int sum_so_far = 0;
                    for (size_t i = 0; i + 1 < rs.size(); ++i) {
                        int p = std::max(1, int(rs[i] / tot * 100.0 + 0.5));
                        pcts.push_back(p);
                        sum_so_far += p;
                    }
                    pcts.push_back(std::max(1, 100 - sum_so_far));
                    std::ostringstream ws;
                    for (size_t i = 0; i < pcts.size(); ++i) {
                        if (i) ws << '/';
                        ws << pcts[i];
                    }
                    g_weights = ws.str();
                }
            }
        }

        // Always emit as user-custom rows (custom=1, origin_auto=0). Auto-generation
        // is disabled globally, so the legacy "first slot fills the auto row" path no
        // longer works (no auto row exists to merge into, and load_custom_entries would
        // silently drop the row). Treat every Bambu mixed slot as a user entry.
        const uint64_t key = canonical_pair(a, b);
        (void)consumed_pairs.insert(key);
        const int custom_flag = 1;
        const int origin_auto = 0;

        if (!first_row) defs << ';';
        first_row = false;
        defs << a << ',' << b
             << ",1," << custom_flag << ',' << mix_b_percent
             << ",0,g" << g_ids
             << ",w" << g_weights
             << ",m" << dist_mode
             << ",d0"
             << ",o" << origin_auto
             << ",u" << next_stable_id++
             << ",c" << encoded_curve
             << ",p" << (per_part_gradient ? 1 : 0)
             << ",e" << (slot_is_gradient ? 1 : 0)
             << ",i" << gradient_direction;
    }

    if (first_row) return;

    std::sort(mixed_indices.begin(), mixed_indices.end(), std::greater<size_t>());
    static const std::vector<std::string> parallel_keys = {
        "filament_colour",
        "filament_settings_id",
        // Mapping entries follow the same physical/mixed slot indices as colours.
        "filament_map",
        "filament_map_2",
        "filament_nozzle_map",
        "filament_diameter_map",
        "filament_replacement_pending",
        "filament_diameter",
        "filament_volume_map",
        "filament_ids",
        "filament_type",
        "filament_is_support",
        "filament_extruder_compatibility",
        "filament_allowed_nozzle_variants",
        "default_filament_colour",
        "filament_colour_type",
        "filament_multi_colour",
        "filament_is_mixed",
        "filament_mixed_components",
        "filament_mixed_sublayer_ratios",
        "filament_mixed_gradient",
        "filament_mixed_gradient_range",
        "filament_mixed_gradient_curve",
        "filament_mixed_gradient_per_part",
    };
    for (const std::string &key : parallel_keys) {
        if (auto it = j.find(key); it != j.end() && it->is_array()) {
            for (size_t idx : mixed_indices)
                if (idx < it->size()) it->erase(it->begin() + idx);
        }
    }

    j["mixed_filament_definitions"]   = defs.str();
    // Gradients are represented by each row's e/c/p/i fields. Keeping the
    // legacy global mode enabled would also gradient ordinary custom mixes.
    j["mixed_filament_gradient_mode"] = std::string("0");

    for (const char *key : {"filament_is_mixed",
                            "filament_mixed_components",
                            "filament_mixed_sublayer_ratios",
                            "filament_mixed_gradient",
                            "filament_mixed_gradient_range",
                            "filament_mixed_gradient_curve",
                            "filament_mixed_gradient_per_part",
                            "filament_colour_type",
                            "filament_multi_colour"}) {
        j.erase(key);
    }

    try {
        boost::nowide::ofstream ofs(json_path);
        ofs << j.dump(4);
    } catch (...) { return; }

    BOOST_LOG_TRIVIAL(info)
        << "normalize_bambu_mixed_filaments_json_file: collapsed "
        << mixed_indices.size() << " mixed slot(s) in " << json_path
        << ", physical_count=" << j["filament_colour"].size()
        << ", definitions=\"" << defs.str() << "\""
        << ", per_row_gradient=1";
}

void PlateData::parse_filament_info(GCodeProcessorResult *result)
{
    if (!result) return;

    PrintEstimatedStatistics &ps                            = result->print_statistics;
    std::vector<float>        m_filament_diameters          = result->filament_diameters;
    std::vector<float>        m_filament_densities          = result->filament_densities;
    auto get_used_filament_from_volume = [m_filament_diameters, m_filament_densities](double volume, int extruder_id) {
        double                    koef = 0.001;
        std::pair<double, double> ret = {koef * volume / (PI * sqr(0.5 * m_filament_diameters[extruder_id])), volume * m_filament_densities[extruder_id] * 0.001};
        return ret;
    };

    for (auto it = ps.total_volumes_per_extruder.begin(); it != ps.total_volumes_per_extruder.end(); it++) {
        double volume                           = it->second;
        auto [used_filament_m, used_filament_g] = get_used_filament_from_volume(volume, it->first);

        FilamentInfo info;
        info.id = it->first;
        info.used_g = used_filament_g;
        info.used_m = used_filament_m;
        slice_filaments_info.push_back(info);
    }

    /* only for test
    GCodeProcessorResult::SliceWarning sw;
    sw.msg = BED_TEMP_TOO_HIGH_THAN_FILAMENT;
    sw.level = 1;
    result->warnings.push_back(sw);
    */
    warnings = result->warnings;
}


//! macro used to mark string used at localization,
//! return same string
#define L(s) (s)
#define _(s) Slic3r::I18N::translate(s)

    // Base class with error messages management
    class _BBS_3MF_Base
    {
        mutable boost::mutex mutex;
        mutable std::vector<std::string> m_errors;

    protected:
        void add_error(const std::string& error) const { boost::unique_lock l(mutex); m_errors.push_back(error); }
        void clear_errors() { m_errors.clear(); }

    public:
        void log_errors()
        {
            for (const std::string& error : m_errors)
                BOOST_LOG_TRIVIAL(error) << error;
        }
    };

    class _BBS_3MF_Importer : public _BBS_3MF_Base
    {
        typedef std::pair<std::string, int> Id; // BBS: encrypt

        struct Component
        {
            Id object_id;
            Transform3d transform;

            explicit Component(Id object_id)
                : object_id(object_id)
                , transform(Transform3d::Identity())
            {
            }

            Component(Id object_id, const Transform3d& transform)
                : object_id(object_id)
                , transform(transform)
            {
            }
        };

        typedef std::vector<Component> ComponentsList;

        struct Geometry
        {
            struct TriangleAttribute
            {
                size_t      triangle_id;
                std::string value;
            };
            using TriangleAttributes = std::vector<TriangleAttribute>;

            std::vector<Vec3f> vertices;
            std::vector<Vec3i32> triangles;
            TriangleAttributes custom_supports;
            TriangleAttributes custom_seam;
            TriangleAttributes mmu_segmentation;
            TriangleAttributes texture_mapping_color;
            TriangleAttributes fuzzy_skin;
            // BBS
            TriangleAttributes face_properties;
            std::vector<TriangleColorBinding> triangle_colors;

            std::vector<SurfaceTriangleUv> image_texture_uvs;
            std::string                    image_texture_file;
            ImageTextureSamplingOptions    image_texture_sampling;
            bool                           image_texture_sampling_set { false };
            bool                           invalid_image_texture { false };

            bool empty() { return vertices.empty() || triangles.empty(); }

            void append_triangle_texture(const std::map<int, ThreeMfTexture2DGroupResource> &groups,
                                         const std::map<int, ThreeMfTexture2DResource> &textures,
                                         const size_t triangle_id,
                                         const char **attributes, unsigned int num_attributes)
            {
                int pid = -1;
                if (!parse_3mf_int_attribute(attributes, num_attributes, PID_ATTR, pid)) {
                    if (!image_texture_uvs.empty() && image_texture_uvs.size() <= triangle_id)
                        image_texture_uvs.resize(triangle_id + 1);
                    return;
                }
                const auto group_it = groups.find(pid);
                if (group_it == groups.end()) {
                    if (!image_texture_uvs.empty() && image_texture_uvs.size() <= triangle_id)
                        image_texture_uvs.resize(triangle_id + 1);
                    return;
                }

                // Keep the no-texture path allocation-free. Once a triangle really
                // references a texture2dgroup, create a dense face-indexed array;
                // resize on subsequent faces so trailing untextured faces stay aligned.
                if (image_texture_uvs.size() <= triangle_id)
                    image_texture_uvs.resize(triangle_id + 1);

                const ThreeMfTexture2DGroupResource &group = group_it->second;
                const auto texture_it = textures.find(group.tex_id);
                if (!group.valid || texture_it == textures.end() || !texture_it->second.valid) {
                    invalid_image_texture = true;
                    return;
                }

                int p1 = 0;
                int p2 = 0;
                int p3 = 0;
                const char *p1_text = bbs_get_attribute_value_charptr(attributes, num_attributes, P1_ATTR);
                const char *p2_text = bbs_get_attribute_value_charptr(attributes, num_attributes, P2_ATTR);
                const char *p3_text = bbs_get_attribute_value_charptr(attributes, num_attributes, P3_ATTR);
                if ((p1_text != nullptr && !parse_3mf_int_attribute(attributes, num_attributes, P1_ATTR, p1)) ||
                    (p2_text != nullptr && !parse_3mf_int_attribute(attributes, num_attributes, P2_ATTR, p2)) ||
                    (p3_text != nullptr && !parse_3mf_int_attribute(attributes, num_attributes, P3_ATTR, p3))) {
                    invalid_image_texture = true;
                    return;
                }
                if (p2_text == nullptr)
                    p2 = p1;
                if (p3_text == nullptr)
                    p3 = p1;
                if (p1 < 0 || p2 < 0 || p3 < 0 || size_t(p1) >= group.coords.size() ||
                    size_t(p2) >= group.coords.size() || size_t(p3) >= group.coords.size()) {
                    invalid_image_texture = true;
                    return;
                }

                const ThreeMfTexture2DResource &texture = texture_it->second;
                if (!image_texture_file.empty() && image_texture_file != texture.path) {
                    invalid_image_texture = true;
                    return;
                }
                if (image_texture_sampling_set && image_texture_sampling != texture.sampling) {
                    invalid_image_texture = true;
                    return;
                }
                if (image_texture_file.empty())
                    image_texture_file = texture.path;
                image_texture_sampling = texture.sampling;
                image_texture_sampling_set = true;

                SurfaceTriangleUv &uv = image_texture_uvs[triangle_id];
                uv.uv[0] = Vec2f(group.coords[size_t(p1)].first, group.coords[size_t(p1)].second);
                uv.uv[1] = Vec2f(group.coords[size_t(p2)].first, group.coords[size_t(p2)].second);
                uv.uv[2] = Vec2f(group.coords[size_t(p3)].first, group.coords[size_t(p3)].second);
                uv.valid = 1;
                if (!uv.finite()) {
                    uv = SurfaceTriangleUv();
                    invalid_image_texture = true;
                }
            }

            void append_triangle_attributes(size_t triangle_id, const char** attributes, unsigned int num_attributes)
            {
                if (attributes == nullptr || num_attributes % 2 != 0)
                    return;
                for (unsigned int attribute = 0; attribute < num_attributes; attribute += 2) {
                    const char* key = attributes[attribute];
                    const char* value = attributes[attribute + 1];
                    if (key == nullptr || value == nullptr || *value == '\0')
                        continue;

                    TriangleAttributes* destination = nullptr;
                    if (::strcmp(key, CUSTOM_SUPPORTS_ATTR) == 0)
                        destination = &custom_supports;
                    else if (::strcmp(key, CUSTOM_SEAM_ATTR) == 0)
                        destination = &custom_seam;
                    else if (::strcmp(key, MMU_SEGMENTATION_ATTR) == 0)
                        destination = &mmu_segmentation;
                    else if (::strcmp(key, TEXTURE_MAPPING_COLOR_ATTR) == 0)
                        destination = &texture_mapping_color;
                    else if (::strcmp(key, CUSTOM_FUZZY_SKIN_ATTR) == 0)
                        destination = &fuzzy_skin;
                    else if (::strcmp(key, FACE_PROPERTY_ATTR) == 0)
                        destination = &face_properties;

                    if (destination != nullptr)
                        destination->push_back({triangle_id, value});
                }
            }

            // backup & restore
            void swap(Geometry& o) {
                std::swap(vertices, o.vertices);
                std::swap(triangles, o.triangles);
                std::swap(custom_supports, o.custom_supports);
                std::swap(custom_seam, o.custom_seam);
                std::swap(mmu_segmentation, o.mmu_segmentation);
                std::swap(texture_mapping_color, o.texture_mapping_color);
                std::swap(fuzzy_skin, o.fuzzy_skin);
                std::swap(face_properties, o.face_properties);
                std::swap(triangle_colors, o.triangle_colors);
                std::swap(image_texture_uvs, o.image_texture_uvs);
                std::swap(image_texture_file, o.image_texture_file);
                std::swap(image_texture_sampling, o.image_texture_sampling);
                std::swap(image_texture_sampling_set, o.image_texture_sampling_set);
                std::swap(invalid_image_texture, o.invalid_image_texture);
            }

            void reset() {
                vertices.clear();
                triangles.clear();
                custom_supports.clear();
                custom_seam.clear();
                mmu_segmentation.clear();
                texture_mapping_color.clear();
                fuzzy_skin.clear();
                face_properties.clear();
                triangle_colors.clear();
                image_texture_uvs.clear();
                image_texture_file.clear();
                image_texture_sampling = ImageTextureSamplingOptions();
                image_texture_sampling_set = false;
                invalid_image_texture = false;
            }
        };

        struct CurrentObject
        {
            // ID of the object inside the 3MF file, 1 based.
            int id;
            // Index of the ModelObject in its respective Model, zero based.
            int model_object_idx;
            Geometry geometry;
            ModelObject* object;
            ComponentsList components;

            //BBS: sub object id
            //int subobject_id;
            std::string name;
            std::string uuid;
            int         pid{-1};
            int         pindex{0};
            //bool is_model_object;

            CurrentObject() { reset(); }

            void reset() {
                id = -1;
                model_object_idx = -1;
                geometry.reset();
                object = nullptr;
                components.clear();
                //BBS: sub object id
                uuid.clear();
                name.clear();
                pid = -1;
                pindex = 0;
            }
        };

        struct CurrentConfig
        {
            int object_id {-1};
            int volume_id {-1};
        };

        struct CurrentInstance
        {
            int object_id;
            int instance_id;
            int identify_id;
        };

        struct Instance
        {
            ModelInstance* instance;
            Transform3d transform;

            Instance(ModelInstance* instance, const Transform3d& transform)
                : instance(instance)
                , transform(transform)
            {
            }
        };

        struct Metadata
        {
            std::string key;
            std::string value;

            Metadata(const std::string& key, const std::string& value)
                : key(key)
                , value(value)
            {
            }
        };

        typedef std::vector<Metadata> MetadataList;

        struct ObjectMetadata
        {
            struct VolumeMetadata
            {
                //BBS: refine the part logic
                unsigned int first_triangle_id;
                unsigned int last_triangle_id;
                int subobject_id;
                MetadataList metadata;
                RepairedMeshErrors mesh_stats;
                ModelVolumeType part_type;
                std::optional<TextConfiguration> text_configuration;
                std::optional<EmbossShape> shape_configuration;
                VolumeMetadata(unsigned int first_triangle_id, unsigned int last_triangle_id, ModelVolumeType type = ModelVolumeType::MODEL_PART)
                    : first_triangle_id(first_triangle_id)
                    , last_triangle_id(last_triangle_id)
                    , part_type(type)
                    , subobject_id(-1)
                {
                }

                VolumeMetadata(int sub_id, ModelVolumeType type = ModelVolumeType::MODEL_PART)
                    : subobject_id(sub_id)
                    , part_type(type)
                    , first_triangle_id(0)
                    , last_triangle_id(0)
                {
                }
            };

            typedef std::vector<VolumeMetadata> VolumeMetadataList;

            MetadataList metadata;
            VolumeMetadataList volumes;
        };

        struct CutObjectInfo
        {
            struct Connector
            {
                int   volume_id;
                int   type;
                float r_tolerance;
                float h_tolerance;
            };
            CutObjectBase          id;
            std::vector<Connector> connectors;
        };

        // Map from a 1 based 3MF object ID to a 0 based ModelObject index inside m_model->objects.
        //typedef std::pair<std::string, int> Id; // BBS: encrypt
        typedef std::map<Id, CurrentObject> IdToCurrentObjectMap;
        typedef std::map<int, std::string> IndexToPathMap;
        typedef std::map<Id, int> IdToModelObjectMap;
        //typedef std::map<Id, ComponentsList> IdToAliasesMap;
        typedef std::vector<Instance> InstancesList;
        typedef std::map<int, ObjectMetadata> IdToMetadataMap;
        //typedef std::map<Id, Geometry> IdToGeometryMap;
        typedef std::map<int, std::vector<coordf_t>> IdToLayerHeightsProfileMap;
        typedef std::map<int, t_layer_config_ranges> IdToLayerConfigRangesMap;
        typedef std::map<int, BrimPoints>             IdToBrimPointsMap;
        typedef std::map<int, CutObjectInfo>         IdToCutObjectInfoMap;
        /*typedef std::map<int, std::vector<sla::SupportPoint>> IdToSlaSupportPointsMap;
        typedef std::map<int, std::vector<sla::DrainHole>> IdToSlaDrainHolesMap;*/
        using PathToEmbossShapeFileMap = std::map<std::string, std::shared_ptr<std::string>>;

        struct ObjectImporter
        {
            IdToCurrentObjectMap object_list;
            CurrentObject *current_object{nullptr};
            std::string object_path;
            std::string zip_path;
            _BBS_3MF_Importer *top_importer{nullptr};
            XML_Parser object_xml_parser;
            bool obj_parse_error { false };
            std::string obj_parse_error_message;

            //local parsed datas
            std::string obj_curr_metadata_name;
            std::string obj_curr_characters;
            float object_unit_factor;
            int object_current_color_group{-1};
            ColorGroupMap object_group_id_to_color;
            std::vector<std::string> object_material_prefixes;
            int object_current_texture_group{-1};
            std::map<int, ThreeMfTexture2DResource> object_texture_resources;
            std::map<int, ThreeMfTexture2DGroupResource> object_texture_groups;
            bool is_bbl_3mf { false };

            ObjectImporter(_BBS_3MF_Importer *importer, std::string file_path, std::string obj_path)
            {
                top_importer = importer;
                object_path = obj_path;
                zip_path = file_path;
            }

            ~ObjectImporter()
            {
                _destroy_object_xml_parser();
            }

            void _destroy_object_xml_parser()
            {
                if (object_xml_parser != nullptr) {
                    XML_ParserFree(object_xml_parser);
                    object_xml_parser = nullptr;
                }
            }

            void _stop_object_xml_parser(const std::string& msg = std::string())
            {
                assert(! obj_parse_error);
                assert(obj_parse_error_message.empty());
                assert(object_xml_parser != nullptr);
                obj_parse_error = true;
                obj_parse_error_message = msg;
                XML_StopParser(object_xml_parser, false);
            }

            bool        object_parse_error()         const { return obj_parse_error; }
            const char* object_parse_error_message() const {
                return obj_parse_error ?
                    // The error was signalled by the user code, not the expat parser.
                    (obj_parse_error_message.empty() ? "Invalid 3MF format" : obj_parse_error_message.c_str()) :
                    // The error was signalled by the expat parser.
                    XML_ErrorString(XML_GetErrorCode(object_xml_parser));
            }

            bool _extract_object_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);

            bool extract_object_model()
            {
                mz_zip_archive archive;
                mz_zip_archive_file_stat stat;
                mz_zip_zero_struct(&archive);

                if (!open_zip_reader(&archive, zip_path)) {
                    top_importer->add_error("Unable to open the zipfile "+ zip_path);
                    return false;
                }

                if (!top_importer->_extract_from_archive(archive, object_path, [this] (mz_zip_archive& archive, const mz_zip_archive_file_stat& stat) {
                    return _extract_object_from_archive(archive, stat);
                }, top_importer->m_load_restore)) {
                    std::string error_msg = std::string("Archive does not contain a valid model for ") + object_path;
                    top_importer->add_error(error_msg);

                    close_zip_reader(&archive);
                    return false;
                }

                close_zip_reader(&archive);

                if (obj_parse_error) {
                    //already add_error inside
                    //top_importer->add_error(object_parse_error_message());
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Found error while extrace object %1%\n")%object_path;
                    return false;
                }
                return true;
            }

            bool _handle_object_start_model(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_model();

            bool _handle_object_start_resources(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_resources();

            bool _handle_object_start_object(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_object();

            bool _handle_object_start_color_group(const char **attributes, unsigned int num_attributes);
            bool _handle_object_end_color_group();

            bool _handle_object_start_color(const char **attributes, unsigned int num_attributes);
            bool _handle_object_end_color();

            bool _handle_object_start_texture_2d(const char **attributes, unsigned int num_attributes);
            bool _handle_object_end_texture_2d();

            bool _handle_object_start_texture_2d_group(const char **attributes, unsigned int num_attributes);
            bool _handle_object_end_texture_2d_group();

            bool _handle_object_start_tex2coord(const char **attributes, unsigned int num_attributes);
            bool _handle_object_end_tex2coord();

            bool _handle_object_start_mesh(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_mesh();

            bool _handle_object_start_vertices(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_vertices();

            bool _handle_object_start_vertex(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_vertex();

            bool _handle_object_start_triangles(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_triangles();

            bool _handle_object_start_triangle(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_triangle();

            bool _handle_object_start_components(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_components();

            bool _handle_object_start_component(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_component();

            bool _handle_object_start_metadata(const char** attributes, unsigned int num_attributes);
            bool _handle_object_end_metadata();

            void _handle_object_start_model_xml_element(const char* name, const char** attributes);
            void _handle_object_end_model_xml_element(const char* name);
            void _handle_object_xml_characters(const XML_Char* s, int len);

            // callbacks to parse the .model file of an object
            static void XMLCALL _handle_object_start_model_xml_element(void* userData, const char* name, const char** attributes);
            static void XMLCALL _handle_object_end_model_xml_element(void* userData, const char* name);
            static void XMLCALL _handle_object_xml_characters(void* userData, const XML_Char* s, int len);
        };

        // Version of the 3mf file
        unsigned int m_version;
        bool m_check_version = false;
        bool m_load_model = false;
        bool m_load_aux = false;
        bool m_load_config = false;
        ModelOnlyFilamentMap *m_model_filaments = nullptr;
        // backup & restore
        bool m_load_restore = false;
        std::string m_backup_path;
        std::string m_origin_file;
        std::unique_ptr<DualWall3mfRestore> m_restored_origin;
        bool m_origin_restore_attempted = false;
        boost::mutex m_origin_restore_mutex;
        // Semantic version of Creality Print, that generated this 3MF.
        boost::optional<Semver> m_bambuslicer_generator_version;
        unsigned int m_fdm_supports_painting_version = 0;
        unsigned int m_seam_painting_version         = 0;
        unsigned int m_mm_painting_version           = 0;
        std::string  m_model_id;
        std::string  m_contry_code;
        std::string  m_designer;
        std::string  m_designer_user_id;
        std::string  m_designer_cover;
        ModelInfo    model_info;
        BBLProject   project_info;
        std::string  m_profile_title;
        std::string  m_profile_cover;
        std::string  m_Profile_description;
        std::string  m_profile_user_id;
        std::string  m_profile_user_name;

        XML_Parser m_xml_parser;
        // Error code returned by the application side of the parser. In that case the expat may not reliably deliver the error state
        // after returning from XML_Parse() function, thus we keep the error state here.
        bool m_parse_error { false };
        std::string m_parse_error_message;
        Model* m_model;
        float m_unit_factor;
        CurrentObject* m_curr_object{nullptr};
        IdToCurrentObjectMap m_current_objects;
        IndexToPathMap       m_index_paths;
        IdToModelObjectMap m_objects;
        //IdToAliasesMap m_objects_aliases;
        InstancesList m_instances;
        //IdToGeometryMap m_geometries;
        //IdToGeometryMap m_orig_geometries; // backup & restore
        CurrentConfig m_curr_config;
        IdToMetadataMap m_objects_metadata;
        IdToCutObjectInfoMap m_cut_object_infos;
        IdToLayerHeightsProfileMap m_layer_heights_profiles;
        IdToLayerConfigRangesMap m_layer_config_ranges;
        IdToBrimPointsMap m_brim_ear_points;
        /*IdToSlaSupportPointsMap m_sla_support_points;
        IdToSlaDrainHolesMap    m_sla_drain_holes;*/
        PathToEmbossShapeFileMap m_path_to_emboss_shape_files;
        std::string m_curr_metadata_name;
        std::string m_curr_characters;
        std::string m_name;
        std::string m_sub_model_path;

        std::string m_start_part_path;
        std::string m_thumbnail_path;
        std::string m_thumbnail_middle;
        std::string m_thumbnail_small;
        std::vector<std::string> m_sub_model_paths;
        std::vector<ObjectImporter*> m_object_importers;

        std::map<int, ModelVolume*> m_shared_meshes;

        //BBS: plater related structures
        bool m_is_bbl_3mf { false };
        bool m_is_oldcreality_3mf { false };
        bool is_legacy_creality_project() const
        {
            const auto app = model_info.metadata_items.find(BBL_APPLICATION_TAG);
            return m_load_model && m_load_config && !m_load_restore && m_bambuslicer_generator_version &&
                   m_bambuslicer_generator_version->maj() > 0 && m_bambuslicer_generator_version->maj() < 8 &&
                   app != model_info.metadata_items.end() && boost::starts_with(app->second, "Creality_Print V");
        }
        Creality3MFConfigInfo m_creality_config_info;
        std::optional<LegacyProjectRecovery> m_legacy_project;
        bool m_legacy_flush_schema { false };
        bool m_migrate_legacy_role_filament_defaults { ENABLE_LEGACY_ROLE_FILAMENT_MIGRATION };
        bool m_parsing_slice_info { false };
        PlateDataMaps m_plater_data;
        std::shared_ptr<const SourceNozzleInventory> m_source_nozzles;
        PlateData* m_curr_plater;
        CurrentInstance m_curr_instance;

        int m_current_color_group{-1};
        ColorGroupMap m_group_id_to_color;
        std::vector<std::string> m_material_prefixes;
        VolumeColorBindings m_volume_color_data;

        struct PendingVolumeAssemble
        {
            int         model_object_index{-1};
            int         volume_id{-1};
            Transform3d transform{Transform3d::Identity()};
        };
        std::vector<PendingVolumeAssemble> m_pending_volume_assemble;
        int m_current_texture_group{-1};
        std::map<int, ThreeMfTexture2DResource> m_texture_resources;
        std::map<int, ThreeMfTexture2DGroupResource> m_texture_groups;
        std::map<std::string, ThreeMfDecodedTexture> m_decoded_textures;
        std::map<std::string, RawAtlasInput> m_decoded_raw_atlases;

    public:
        explicit _BBS_3MF_Importer(ModelOnlyFilamentMap *model_filaments = nullptr);
        ~_BBS_3MF_Importer();

        //BBS: add plate data related logic
        // add backup & restore logic
        bool load_model_from_file(const std::string& filename, Model& model, PlateDataPtrs& plate_data_list, std::vector<Preset*>& project_presets, DynamicPrintConfig& config,
            ConfigSubstitutionContext& config_substitutions, LoadStrategy strategy, bool& is_bbl_3mf, Semver& file_version, Import3mfProgressFn proFn = nullptr, BBLProject *project = nullptr, int plate_id = 0);
        bool get_thumbnail(const std::string &filename, std::string &data);
        bool load_gcode_3mf_from_stream(std::istream & data, Model& model, PlateDataPtrs& plate_data_list, DynamicPrintConfig& config, Semver& file_version);
        unsigned int version() const { return m_version; }
        bool check_3mf_model_config(const std::string& filename);
        IdToModelObjectMap& objects() { return m_objects; }
        const ColorGroupMap& color_groups() const { return m_group_id_to_color; }
        const VolumeColorBindings& volume_colors() const { return m_volume_color_data; }
        LegacyProjectRecovery take_recovery() { return std::move(m_legacy_project).value_or(LegacyProjectRecovery{}); }

    private:
        void _destroy_xml_parser();
        void _stop_xml_parser(const std::string& msg = std::string());

        bool        parse_error()         const { return m_parse_error; }
        const char* parse_error_message() const {
            return m_parse_error ?
                // The error was signalled by the user code, not the expat parser.
                (m_parse_error_message.empty() ? "Invalid 3MF format" : m_parse_error_message.c_str()) :
                // The error was signalled by the expat parser.
                XML_ErrorString(XML_GetErrorCode(m_xml_parser));
        }

        //BBS: add plate data related logic
        // add backup & restore logic
        bool _load_model_from_file(std::string filename, Model& model, PlateDataPtrs& plate_data_list, std::vector<Preset*>& project_presets, DynamicPrintConfig& config, ConfigSubstitutionContext& config_substitutions, Import3mfProgressFn proFn = nullptr,
            BBLProject* project = nullptr, int plate_id = 0);
        bool _is_svg_shape_file(const std::string &filename) const;
        bool _extract_from_archive(mz_zip_archive& archive, std::string const & path, std::function<bool (mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)>, bool restore = false);
        bool _extract_xml_from_archive(mz_zip_archive& archive, std::string const & path, XML_StartElementHandler start_handler, XML_EndElementHandler end_handler);
        bool _extract_xml_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, XML_StartElementHandler start_handler, XML_EndElementHandler end_handler);
        bool _extract_model_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);
        void _extract_cut_information_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, ConfigSubstitutionContext& config_substitutions);
        void _extract_layer_heights_profile_config_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);
        void _extract_layer_config_ranges_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, ConfigSubstitutionContext& config_substitutions);
        void _extract_sla_support_points_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);
        void _extract_sla_drain_holes_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);
        void _extract_brim_ear_points_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);

        void _extract_custom_gcode_per_print_z_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);

        void _extract_print_config_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, DynamicPrintConfig& config, ConfigSubstitutionContext& subs_context, const std::string& archive_filename);
        //BBS: add project config file logic
        bool _extract_project_config_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, DynamicPrintConfig& config, ConfigSubstitutionContext& subs_context, Model& model);
        //BBS: extract project embedded presets
        void _extract_project_embedded_presets_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, std::vector<Preset*>&project_presets, Model& model, Preset::Type type, bool use_json = true);

        bool _extract_file_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat,
                                        const std::string& path, const std::string& directory);
        void _extract_embossed_svg_shape_file(const std::string &filename, mz_zip_archive &archive, const mz_zip_archive_file_stat &stat);
        void _extract_assembly_tree_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);
        void _extract_assembly_steps_json_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);
        void _extract_assembly_model_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat);

        // handlers to parse the .model file
        void _handle_start_model_xml_element(const char* name, const char** attributes);
        void _handle_end_model_xml_element(const char* name);
        void _handle_xml_characters(const XML_Char* s, int len);

        // handlers to parse the MODEL_CONFIG_FILE file
        void _handle_start_config_xml_element(const char* name, const char** attributes);
        void _handle_end_config_xml_element(const char* name);

        bool _handle_start_model(const char** attributes, unsigned int num_attributes);
        bool _handle_end_model();

        bool _handle_start_resources(const char** attributes, unsigned int num_attributes);
        bool _handle_end_resources();

        bool _handle_start_object(const char** attributes, unsigned int num_attributes);
        bool _handle_end_object();

        bool _handle_start_color_group(const char **attributes, unsigned int num_attributes);
        bool _handle_end_color_group();

        bool _handle_start_color(const char **attributes, unsigned int num_attributes);
        bool _handle_end_color();

        bool _handle_start_texture_2d(const char **attributes, unsigned int num_attributes);
        bool _handle_end_texture_2d();

        bool _handle_start_texture_2d_group(const char **attributes, unsigned int num_attributes);
        bool _handle_end_texture_2d_group();

        bool _handle_start_tex2coord(const char **attributes, unsigned int num_attributes);
        bool _handle_end_tex2coord();

        bool _handle_start_mesh(const char** attributes, unsigned int num_attributes);
        bool _handle_end_mesh();

        bool _handle_start_vertices(const char** attributes, unsigned int num_attributes);
        bool _handle_end_vertices();

        bool _handle_start_vertex(const char** attributes, unsigned int num_attributes);
        bool _handle_end_vertex();

        bool _handle_start_triangles(const char** attributes, unsigned int num_attributes);
        bool _handle_end_triangles();

        bool _handle_start_triangle(const char** attributes, unsigned int num_attributes);
        bool _handle_end_triangle();

        bool _handle_start_components(const char** attributes, unsigned int num_attributes);
        bool _handle_end_components();

        bool _handle_start_component(const char** attributes, unsigned int num_attributes);
        bool _handle_end_component();

        bool _handle_start_build(const char** attributes, unsigned int num_attributes);
        bool _handle_end_build();

        bool _handle_start_item(const char** attributes, unsigned int num_attributes);
        bool _handle_end_item();

        bool _handle_start_metadata(const char** attributes, unsigned int num_attributes);
        bool _handle_end_metadata();

        bool _handle_start_text_configuration(const char** attributes, unsigned int num_attributes);
        bool _handle_start_shape_configuration(const char **attributes, unsigned int num_attributes);

        bool _create_object_instance(std::string const & path, int object_id, const Transform3d& transform, const bool printable, const bool auto_drop, unsigned int recur_counter);

        void _apply_transform(ModelInstance& instance, const Transform3d& transform);

        bool _handle_start_config(const char** attributes, unsigned int num_attributes);
        bool _handle_end_config();

        bool _handle_start_config_object(const char** attributes, unsigned int num_attributes);
        bool _handle_end_config_object();

        bool _handle_start_config_volume(const char** attributes, unsigned int num_attributes);
        bool _handle_start_config_volume_mesh(const char** attributes, unsigned int num_attributes);
        bool _handle_end_config_volume();
        bool _handle_end_config_volume_mesh();

        bool _handle_start_config_metadata(const char** attributes, unsigned int num_attributes);
        bool _handle_end_config_metadata();

        bool _handle_start_config_filament(const char** attributes, unsigned int num_attributes);
        bool _handle_end_config_filament();

        bool _handle_start_config_warning(const char** attributes, unsigned int num_attributes);
        bool _handle_end_config_warning();

        //BBS: add plater config parse functions
        bool _handle_start_config_plater(const char** attributes, unsigned int num_attributes);
        bool _handle_end_config_plater();

        bool _handle_start_config_plater_instance(const char** attributes, unsigned int num_attributes);
        bool _handle_end_config_plater_instance();

        bool _handle_start_assemble(const char** attributes, unsigned int num_attributes);
        bool _handle_end_assemble();

        bool _handle_start_assemble_item(const char** attributes, unsigned int num_attributes);
        bool _handle_end_assemble_item();

        bool _handle_start_text_info_item(const char **attributes, unsigned int num_attributes);
        bool _handle_end_text_info_item();

        // BBS: callbacks to parse the .rels file
        static void XMLCALL _handle_start_relationships_element(void* userData, const char* name, const char** attributes);
        static void XMLCALL _handle_end_relationships_element(void* userData, const char* name);

        void _handle_start_relationships_element(const char* name, const char** attributes);
        void _handle_end_relationships_element(const char* name);

        bool _handle_start_relationship(const char** attributes, unsigned int num_attributes);

        void _generate_current_object_list(std::vector<Component> &sub_objects, Id object_id, IdToCurrentObjectMap& current_objects);
        void _load_referenced_texture_images(mz_zip_archive &archive);
        bool _generate_volumes_new(ModelObject& object, const std::vector<Component> &sub_objects, const ObjectMetadata::VolumeMetadataList& volumes, ConfigSubstitutionContext& config_substitutions);
        //bool _generate_volumes(ModelObject& object, const Geometry& geometry, const ObjectMetadata::VolumeMetadataList& volumes, ConfigSubstitutionContext& config_substitutions);

        // callbacks to parse the .model file
        static void XMLCALL _handle_start_model_xml_element(void* userData, const char* name, const char** attributes);
        static void XMLCALL _handle_end_model_xml_element(void* userData, const char* name);
        static void XMLCALL _handle_xml_characters(void* userData, const XML_Char* s, int len);

        // callbacks to parse the MODEL_CONFIG_FILE file
        static void XMLCALL _handle_start_config_xml_element(void* userData, const char* name, const char** attributes);
        static void XMLCALL _handle_end_config_xml_element(void* userData, const char* name);
    };

    _BBS_3MF_Importer::_BBS_3MF_Importer(ModelOnlyFilamentMap *model_filaments)
        : m_version(0)
        , m_check_version(false)
        , m_model_filaments(model_filaments)
        , m_xml_parser(nullptr)
        , m_model(nullptr)
        , m_unit_factor(1.0f)
        , m_curr_metadata_name("")
        , m_curr_characters("")
        , m_name("")
        , m_curr_plater(nullptr)
    {
    }

    _BBS_3MF_Importer::~_BBS_3MF_Importer()
    {
        _destroy_xml_parser();
        clear_errors();

        if (m_curr_object) {
            delete m_curr_object;
            m_curr_object = nullptr;
        }
        m_current_objects.clear();
        m_index_paths.clear();
        m_objects.clear();
        m_instances.clear();
        m_objects_metadata.clear();
        m_curr_metadata_name.clear();
        m_curr_characters.clear();

        std::map<int, PlateData*>::iterator it = m_plater_data.begin();
        while (it != m_plater_data.end())
        {
            delete it->second;
            it++;
        }
        m_plater_data.clear();
    }

    //BBS: add plate data related logic
        // add backup & restore logic
    bool _BBS_3MF_Importer::load_model_from_file(const std::string& filename, Model& model, PlateDataPtrs& plate_data_list, std::vector<Preset*>& project_presets, DynamicPrintConfig& config,
        ConfigSubstitutionContext& config_substitutions, LoadStrategy strategy, bool& is_bbl_3mf, Semver& file_version, Import3mfProgressFn proFn, BBLProject *project, int plate_id)
    {
        m_version = 0;
        m_fdm_supports_painting_version = 0;
        m_seam_painting_version = 0;
        m_mm_painting_version = 0;
        m_check_version = strategy & LoadStrategy::CheckVersion;
        //BBS: auxiliary data
        m_load_model  = strategy & LoadStrategy::LoadModel;
        m_load_aux = strategy & LoadStrategy::LoadAuxiliary;
        m_load_restore = strategy & LoadStrategy::Restore;
        m_origin_file.clear();
        m_restored_origin.reset();
        m_origin_restore_attempted = false;
        m_load_config = strategy & LoadStrategy::LoadConfig;
        m_creality_config_info = Creality3MFConfigInfo();
        m_legacy_project.reset();
        m_migrate_legacy_role_filament_defaults = ENABLE_LEGACY_ROLE_FILAMENT_MIGRATION;
        m_model = &model;
        m_unit_factor = 1.0f;
        m_curr_object = nullptr;
        m_current_objects.clear();
        m_index_paths.clear();
        m_objects.clear();
        m_current_texture_group = -1;
        m_texture_resources.clear();
        m_texture_groups.clear();
        m_decoded_textures.clear();
        m_decoded_raw_atlases.clear();
        //m_objects_aliases.clear();
        m_instances.clear();
        //m_geometries.clear();
        m_curr_config.object_id = -1;
        m_curr_config.volume_id = -1;
        m_objects_metadata.clear();
        m_layer_heights_profiles.clear();
        m_layer_config_ranges.clear();
        m_brim_ear_points.clear();
        //m_sla_support_points.clear();
        m_curr_metadata_name.clear();
        m_curr_characters.clear();
        //BBS: plater data init
        m_plater_data.clear();
        m_source_nozzles.reset();
        m_curr_instance.object_id = -1;
        m_curr_instance.instance_id = -1;
        m_curr_instance.identify_id = 0;
        clear_errors();

        // restore
        if (m_load_restore) {
            m_backup_path = filename.substr(0, filename.size() - 5);
            model.set_backup_path(m_backup_path);
            try {
                if (boost::filesystem::exists(model.get_backup_path() + "/origin.txt"))
                    load_string_file(model.get_backup_path() + "/origin.txt", m_origin_file);
            } catch (...) {}
            save_string_file(
                model.get_backup_path() + "/lock.txt",
                boost::lexical_cast<std::string>(get_current_pid()));
        }
        else {
            m_backup_path = model.get_backup_path();
        }
        bool result = _load_model_from_file(filename, model, plate_data_list, project_presets, config, config_substitutions, proFn, project, plate_id);
        is_bbl_3mf = m_is_bbl_3mf;
        if (m_bambuslicer_generator_version)
            file_version = *m_bambuslicer_generator_version;
        // save for restore
        if (result && m_load_aux && !m_load_restore) {
            save_string_file(model.get_backup_path() + "/origin.txt", filename);
        }
        if (m_load_restore && !result) // not clear failed backup data for later analyze
            model.set_backup_path("detach");
        return result;
    }

    bool _BBS_3MF_Importer::get_thumbnail(const std::string &filename, std::string &data)
    {
        mz_zip_archive archive;
        mz_zip_zero_struct(&archive);

        struct close_lock
        {
            mz_zip_archive *archive;
            void            close()
            {
                if (archive) {
                    close_zip_reader(archive);
                    archive = nullptr;
                }
            }
            ~close_lock() { close(); }
        } lock{&archive};

        if (!open_zip_reader(&archive, filename)) {
            add_error("Unable to open the file"+filename);
            return false;
        }

        // BBS: load relationships
        if (!_extract_xml_from_archive(archive, RELATIONSHIPS_FILE, _handle_start_relationships_element, _handle_end_relationships_element))
            return false;
        if (m_thumbnail_middle.empty()) m_thumbnail_middle = m_thumbnail_path;
        if (!m_thumbnail_middle.empty()) {
            return _extract_from_archive(archive, m_thumbnail_middle, [&data](auto &archive, auto const &stat) -> bool {
                data.resize(stat.m_uncomp_size);
                return mz_zip_reader_extract_to_mem(&archive, stat.m_file_index, data.data(), data.size(), 0);
            });
        }
        return _extract_from_archive(archive, THUMBNAIL_FILE, [&data](auto &archive, auto const &stat) -> bool {
            data.resize(stat.m_uncomp_size);
            return mz_zip_reader_extract_to_mem(&archive, stat.m_file_index, data.data(), data.size(), 0);
        });
    }

    static size_t mz_zip_read_istream(void *pOpaque, mz_uint64 file_ofs, void *pBuf, size_t n)
    {
        auto & is = *reinterpret_cast<std::istream*>(pOpaque);
        is.seekg(file_ofs, std::istream::beg);
        if (!is)
            return 0;
        is.read((char *)pBuf, n);
        return is.gcount();
    }

    bool _BBS_3MF_Importer::load_gcode_3mf_from_stream(std::istream &data, Model &model, PlateDataPtrs &plate_data_list, DynamicPrintConfig &config, Semver &file_version)
    {
        mz_zip_archive archive;
        mz_zip_zero_struct(&archive);
        archive.m_pRead = mz_zip_read_istream;
        archive.m_pIO_opaque = &data;

        data.seekg(0, std::istream::end);
        mz_uint64 size = data.tellg();
        data.seekg(0, std::istream::beg);
        if (!mz_zip_reader_init(&archive, size, 0))
            return false;

        struct close_lock
        {
            mz_zip_archive *archive;
            void            close()
            {
                if (archive) {
                    mz_zip_reader_end(archive);
                    archive = nullptr;
                }
            }
            ~close_lock() { close(); }
        } lock{&archive};

        std::vector<std::string> entry_paths;
        if (!ThreeMFArchive::validated_paths(archive, entry_paths, Slic3r::decode_path)) {
            add_error("Invalid or unsafe file path in 3MF archive");
            return false;
        }

        // BBS: load relationships
        if (!_extract_xml_from_archive(archive, RELATIONSHIPS_FILE, _handle_start_relationships_element, _handle_end_relationships_element))
            return false;
        if (m_start_part_path.empty())
            return false;

        //extract model files
        m_model = &model;
        if (!_extract_from_archive(archive, m_start_part_path, [this] (mz_zip_archive& archive, const mz_zip_archive_file_stat& stat) {
                    return _extract_model_from_archive(archive, stat);
            })) {
            add_error("Archive does not contain a valid model");
            return false;
        }

        if (!m_designer.empty()) {
            m_model->design_info                 = std::make_shared<ModelDesignInfo>();
            m_model->design_info->DesignerUserId = m_designer_user_id;
            m_model->design_info->Designer       = m_designer;
        }

        m_model->profile_info                     = std::make_shared<ModelProfileInfo>();
        m_model->profile_info->ProfileTile        = m_profile_title;
        m_model->profile_info->ProfileCover       = m_profile_cover;
        m_model->profile_info->ProfileDescription = m_Profile_description;
        m_model->profile_info->ProfileUserId      = m_profile_user_id;
        m_model->profile_info->ProfileUserName    = m_profile_user_name;

        m_model->model_info = std::make_shared<ModelInfo>();
        m_model->model_info->load(model_info);

        if (m_thumbnail_middle.empty()) m_thumbnail_middle = m_thumbnail_path;
        if (m_thumbnail_small.empty()) m_thumbnail_small = m_thumbnail_path;
        if (!m_thumbnail_small.empty() && m_thumbnail_small.front() == '/')
            m_thumbnail_small.erase(m_thumbnail_small.begin());
        if (!m_thumbnail_middle.empty() && m_thumbnail_middle.front() == '/')
            m_thumbnail_middle.erase(m_thumbnail_middle.begin());
        m_model->model_info->metadata_items.emplace("Thumbnail", m_thumbnail_middle);
        m_model->model_info->metadata_items.emplace("Poster", m_thumbnail_middle);

        // we then loop again the entries to read other files stored in the archive
        mz_uint num_entries = mz_zip_reader_get_num_files(&archive);
        mz_zip_archive_file_stat stat;
        for (mz_uint i = 0; i < num_entries; ++i) {
            if (mz_zip_reader_file_stat(&archive, i, &stat)) {
                const std::string name = ThreeMFArchive::package_name(stat.m_filename);

                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format("extract %1%th file %2%, total=%3%\n")%(i+1)%name%num_entries;

                if (boost::algorithm::iequals(name, BBS_PROJECT_CONFIG_FILE)) {
                    // extract slic3r print config file
                    ConfigSubstitutionContext config_substitutions(ForwardCompatibilitySubstitutionRule::Disable);
                    if (!_extract_project_config_from_archive(archive, stat, config, config_substitutions, model))
                        return false;
                }
                else if (boost::algorithm::iequals(name, BBS_MODEL_CONFIG_FILE)) {
                    // extract slic3r model config file
                    if (!_extract_xml_from_archive(archive, stat, _handle_start_config_xml_element, _handle_end_config_xml_element)) {
                        add_error("Archive does not contain a valid model config");
                        return false;
                    }
                }
                else if (boost::algorithm::iequals(name, SLICE_INFO_CONFIG_FILE)) {
                    m_parsing_slice_info = true;
                    //extract slice info from archive
                    _extract_xml_from_archive(archive, stat, _handle_start_config_xml_element, _handle_end_config_xml_element);
                    m_parsing_slice_info = false;
                }
            }
        }

        //BBS: load the plate info into plate_data_list
        std::map<int, PlateData*>::iterator it = m_plater_data.begin();
        plate_data_list.clear();
        plate_data_list.reserve(m_plater_data.size());
        for (unsigned int i = 0; i < m_plater_data.size(); i++)
        {
            PlateData* plate = new PlateData();
            plate_data_list.push_back(plate);
        }
        while (it != m_plater_data.end())
        {
            if (it->first > m_plater_data.size())
            {
                add_error("invalid plate index");
                return false;
            }
            PlateData * plate = plate_data_list[it->first-1];
            plate->locked = it->second->locked;
            plate->plate_index = it->second->plate_index-1;
            plate->obj_inst_map = it->second->obj_inst_map;
            plate->source_filament_maps = it->second->source_filament_maps;
            plate->source_nozzles = m_source_nozzles;
            plate->gcode_file = it->second->gcode_file;
            plate->gcode_prediction = it->second->gcode_prediction;
            plate->gcode_weight = it->second->gcode_weight;
            plate->toolpath_outside = it->second->toolpath_outside;
            plate->is_support_used = it->second->is_support_used;
            plate->is_label_object_enabled = it->second->is_label_object_enabled;
            plate->skipped_objects = it->second->skipped_objects;
            plate->slice_filaments_info = it->second->slice_filaments_info;
            plate->printer_model_id = it->second->printer_model_id;
            plate->nozzle_diameters = it->second->nozzle_diameters;
            plate->warnings = it->second->warnings;
            plate->thumbnail_file = it->second->thumbnail_file;
            if (plate->thumbnail_file.empty()) {
                plate->thumbnail_file = plate->gcode_file;
                boost::algorithm::replace_all(plate->thumbnail_file, ".gcode", ".png");
            }
            //plate->pattern_file = it->second->pattern_file;
            plate->no_light_thumbnail_file = it->second->no_light_thumbnail_file;
            plate->top_file = it->second->top_file;
            plate->pick_file = it->second->pick_file.empty();
            plate->pattern_bbox_file = it->second->pattern_bbox_file.empty();
            plate->config = it->second->config;

            if (!plate->thumbnail_file.empty())
                _extract_from_archive(archive, plate->thumbnail_file, [&pixels = plate_data_list[it->first - 1]->plate_thumbnail.pixels](auto &archive, auto const &stat) -> bool {
                    pixels.resize(stat.m_uncomp_size);
                    return mz_zip_reader_extract_to_mem(&archive, stat.m_file_index, pixels.data(), pixels.size(), 0);
                });

            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", plate %1%, thumbnail_file=%2%, no_light_thumbnail_file=%3%")%it->first %plate->thumbnail_file %plate->no_light_thumbnail_file;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", top_thumbnail_file=%1%, pick_thumbnail_file=%2%")%plate->top_file %plate->pick_file;
            it++;
        }

        lock.close();

        return true;
    }

    void _BBS_3MF_Importer::_destroy_xml_parser()
    {
        if (m_xml_parser != nullptr) {
            XML_ParserFree(m_xml_parser);
            m_xml_parser = nullptr;
        }
    }

    void _BBS_3MF_Importer::_stop_xml_parser(const std::string &msg)
    {
        assert(! m_parse_error);
        assert(m_parse_error_message.empty());
        assert(m_xml_parser != nullptr);
        m_parse_error = true;
        m_parse_error_message = msg;
        XML_StopParser(m_xml_parser, false);
    }

    //BBS: add plate data related logic
    bool _BBS_3MF_Importer::_load_model_from_file(
        std::string filename,
        Model& model,
        PlateDataPtrs& plate_data_list,
        std::vector<Preset*>& project_presets,
        DynamicPrintConfig& config,
        ConfigSubstitutionContext& config_substitutions,
        Import3mfProgressFn proFn,
        BBLProject *project,
        int plate_id)
    {
        const auto import_total_start = ModelImportClock::now();
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=2 parent=FORMAT_LOAD stage=BBS_3MF_IMPORT_TOTAL START file=\"" << filename << "\"";

        const auto archive_preamble_start = ModelImportClock::now();
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=ARCHIVE_PREAMBLE START";
        bool cb_cancel = false;
        //BBS progress point
        // prepare restore
        if (m_load_restore) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format("import 3mf IMPORT_STAGE_RESTORE\n");
            if (proFn) {
                proFn(IMPORT_STAGE_RESTORE, 0, 1, cb_cancel);
                if (cb_cancel)
                    return false;
            }
        }

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format("import 3mf IMPORT_STAGE_OPEN, m_load_restore=%1%\n")%m_load_restore;
        if (proFn) {
            proFn(IMPORT_STAGE_OPEN, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        // Preserve the original filename for source paths and backup recovery.
        auto restored = restore_dual_wall_3mf(filename);
        const std::string& effective_archive_path = restored ? restored->path : filename;

        mz_zip_archive archive;
        mz_zip_zero_struct(&archive);

        struct close_lock
        {
            mz_zip_archive * archive;
            void close() {
                if (archive) {
                    close_zip_reader(archive);
                    archive = nullptr;
                }
            }
            ~close_lock() {
                close();
            }
        } lock{ &archive };

        if (!open_zip_reader(&archive, effective_archive_path)) {
            add_error("Unable to open the file"+filename);
            return false;
        }

        std::vector<std::string> entry_paths;
        if (!ThreeMFArchive::validated_paths(archive, entry_paths, Slic3r::decode_path)) {
            add_error("Invalid or unsafe file path in 3MF archive");
            return false;
        }

        mz_uint num_entries = mz_zip_reader_get_num_files(&archive);

        mz_zip_archive_file_stat stat;

        m_name = boost::filesystem::path(filename).stem().string();
        m_creality_config_info = read_creality_3mf_config_from_archive(archive);
        m_migrate_legacy_role_filament_defaults = ENABLE_LEGACY_ROLE_FILAMENT_MIGRATION &&
                                                  should_migrate_legacy_role_filament_defaults(m_creality_config_info);
        BOOST_LOG_TRIVIAL(info) << "3mf role filament migration: has_creality_config="
                                << m_creality_config_info.has_config
                                << ", is_creality=" << m_creality_config_info.is_creality
                                << ", is_makenow=" << m_creality_config_info.is_makenow
                                << ", app_version=" << m_creality_config_info.app_version
                                << ", migrate_legacy_defaults=" << m_migrate_legacy_role_filament_defaults;

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format("import 3mf IMPORT_STAGE_READ_FILES\n");
        if (proFn) {
            proFn(IMPORT_STAGE_READ_FILES, 0, 3, cb_cancel);
            if (cb_cancel)
                return false;
        }

        BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=ARCHIVE_PREAMBLE END elapsed_ms="
                                   << model_import_elapsed_ms(archive_preamble_start)
                                   << " entries=" << num_entries;

        const auto model_xml_parse_start = ModelImportClock::now();
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=MODEL_XML_PARSE START";

        // BBS: load relationships
        const auto relationships_parse_start = kDetailed3mfImportTimingLogs ? ModelImportClock::now() : ModelImportClock::time_point{};
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=RELATIONSHIPS_PARSE START";
        const bool relationships_parse_result =
            _extract_xml_from_archive(archive, RELATIONSHIPS_FILE, _handle_start_relationships_element, _handle_end_relationships_element);
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=RELATIONSHIPS_PARSE END elapsed_ms="
                                       << model_import_elapsed_ms(relationships_parse_start)
                                       << " result=" << relationships_parse_result;
        if (!relationships_parse_result)
            return false;
        if (m_start_part_path.empty())
            return false;
        // BBS: load sub models (Production Extension)
        std::string sub_rels = m_start_part_path;
        sub_rels.insert(boost::find_last(sub_rels, "/").end() - sub_rels.begin(), "_rels/");
        sub_rels.append(".rels");
        if (sub_rels.front() == '/') sub_rels = sub_rels.substr(1);

        //check whether sub relation file is exist or not
        int sub_index = ThreeMFArchive::locate_part(archive, sub_rels);
        if (sub_index == -1) {
            //no submodule files found, use only one 3dmodel.model
        }
        else {
            const auto sub_relationships_parse_start = kDetailed3mfImportTimingLogs ? ModelImportClock::now() : ModelImportClock::time_point{};
            if constexpr (kDetailed3mfImportTimingLogs)
                BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=SUB_RELATIONSHIPS_PARSE START";
            const bool sub_relationships_parse_result =
                _extract_xml_from_archive(archive, sub_rels, _handle_start_relationships_element, _handle_end_relationships_element);
            if constexpr (kDetailed3mfImportTimingLogs)
                BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=SUB_RELATIONSHIPS_PARSE END elapsed_ms="
                                           << model_import_elapsed_ms(sub_relationships_parse_start)
                                           << " result=" << sub_relationships_parse_result;
            int index = 0;

#if 0
            for (auto path : m_sub_model_paths) {
                if (proFn) {
                    proFn(IMPORT_STAGE_READ_FILES, ++index, 3 + m_sub_model_paths.size(), cb_cancel);
                    if (cb_cancel)
                        return false;
                }
                else
                    ++index;
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", read %1%th sub model file %2%\n")%index %path;
                m_sub_model_path = path;
                if (!_extract_from_archive(archive, path, [this] (mz_zip_archive& archive, const mz_zip_archive_file_stat& stat) {
                    return _extract_model_from_archive(archive, stat);
                }, m_load_restore)) {
                    add_error("Archive does not contain a valid model");
                    return false;
                }
                m_sub_model_path.clear();
            }
#else
            for (auto path : m_sub_model_paths) {
                ObjectImporter *object_importer = new ObjectImporter(this, effective_archive_path, path);
                m_object_importers.push_back(object_importer);
            }

            bool object_load_result = true;
            boost::mutex mutex;
            const auto submodel_parse_start = kDetailed3mfImportTimingLogs ? ModelImportClock::now() : ModelImportClock::time_point{};
            if constexpr (kDetailed3mfImportTimingLogs)
                BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=SUBMODEL_PARSE START parallel=true submodels="
                                           << m_object_importers.size();
            tbb::parallel_for(tbb::blocked_range<size_t>(0, m_object_importers.size()),
                                [this, &mutex, &object_load_result](const tbb::blocked_range<size_t>& importer_range) {
                                    CNumericLocalesSetter locales_setter;
                                    for (size_t object_index = importer_range.begin(); object_index < importer_range.end();
                                        ++object_index) {
                                        bool result = m_object_importers[object_index]->extract_object_model();
                                        {
                                            boost::unique_lock l(mutex);
                                            object_load_result &= result;
                                        }
                                    }
                                });

            if constexpr (kDetailed3mfImportTimingLogs)
                BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=SUBMODEL_PARSE END elapsed_ms="
                                           << model_import_elapsed_ms(submodel_parse_start)
                                           << " parallel=true"
                                           << " submodels=" << m_object_importers.size()
                                           << " result=" << object_load_result;

            if (!object_load_result) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", loading sub-objects error\n");
                return false;
            }

            //merge these objects into one
            const auto submodel_merge_start = kDetailed3mfImportTimingLogs ? ModelImportClock::now() : ModelImportClock::time_point{};
            if constexpr (kDetailed3mfImportTimingLogs)
                BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=SUBMODEL_MERGE START submodels="
                                           << m_object_importers.size();
            for (auto obj_importer : m_object_importers) {
                m_current_objects.merge(obj_importer->object_list);
                m_group_id_to_color.merge(obj_importer->object_group_id_to_color);
                delete obj_importer;
            }
            m_object_importers.clear();
            if constexpr (kDetailed3mfImportTimingLogs)
                BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=SUBMODEL_MERGE END elapsed_ms="
                                           << model_import_elapsed_ms(submodel_merge_start)
                                           << " objects=" << m_current_objects.size();
#endif
            // BBS: load root model
            if (proFn) {
                proFn(IMPORT_STAGE_READ_FILES, 2, 3, cb_cancel);
                if (cb_cancel)
                    return false;
            }
        }

        //extract model files
        const auto root_model_parse_start = kDetailed3mfImportTimingLogs ? ModelImportClock::now() : ModelImportClock::time_point{};
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=ROOT_MODEL_PARSE START path=\""
                                       << m_start_part_path << "\"";
        const bool root_model_parse_result =
            _extract_from_archive(archive, m_start_part_path, [this] (mz_zip_archive& archive, const mz_zip_archive_file_stat& stat) {
                return _extract_model_from_archive(archive, stat);
            });
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=4 parent=MODEL_XML_PARSE stage=ROOT_MODEL_PARSE END elapsed_ms="
                                       << model_import_elapsed_ms(root_model_parse_start)
                                       << " result=" << root_model_parse_result;
        if (!root_model_parse_result) {
            add_error("Archive does not contain a valid model");
            return false;
        }

        if (!m_designer.empty()) {
            m_model->design_info = std::make_shared<ModelDesignInfo>();
            m_model->design_info->DesignerUserId = m_designer_user_id;
            m_model->design_info->Designer = m_designer;
        }

        m_model->profile_info = std::make_shared<ModelProfileInfo>();
        m_model->profile_info->ProfileTile = m_profile_title;
        m_model->profile_info->ProfileCover = m_profile_cover;
        m_model->profile_info->ProfileDescription = m_Profile_description;
        m_model->profile_info->ProfileUserId = m_profile_user_id;
        m_model->profile_info->ProfileUserName = m_profile_user_name;


        m_model->model_info = std::make_shared<ModelInfo>();
        m_model->model_info->load(model_info);
        if (!m_thumbnail_small.empty()) m_model->model_info->metadata_items.emplace("Thumbnail_Small", m_thumbnail_small);
        if (!m_thumbnail_middle.empty()) m_model->model_info->metadata_items.emplace("Thumbnail_Middle", m_thumbnail_middle);

        //got project id
        if (project) {
            project->project_model_id = m_model_id;
            project->project_country_code = m_contry_code;
        }

        // Orca: skip version check
        bool dont_load_config = !m_load_config;
        // if (m_bambuslicer_generator_version) {
        //     Semver app_version = *(Semver::parse(CREALITYPRINT_VERSION));
        //     Semver file_version = *m_bambuslicer_generator_version;
        //     if (file_version.maj() != app_version.maj())
        //         dont_load_config = true;
        // }
        // else {
        //     m_bambuslicer_generator_version = Semver::parse("0.0.0.0");
        //     dont_load_config = true;
        // }

        BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=MODEL_XML_PARSE END elapsed_ms="
                                   << model_import_elapsed_ms(model_xml_parse_start)
                                   << " parsed_objects=" << m_current_objects.size();

        // Embedded presets and height ranges may precede the project in the ZIP.
        // Establish the import policy before parsing any of their settings.
        mz_uint project_index = num_entries;
        if (!dont_load_config && m_creality_config_info.is_creality) {
            for (mz_uint i = 0; i < num_entries; ++i) {
                if (!boost::iequals(entry_paths[i], BBS_PROJECT_CONFIG_FILE))
                    continue;
                if (!mz_zip_reader_file_stat(&archive, i, &stat) ||
                    !_extract_project_config_from_archive(archive, stat, config, config_substitutions, model))
                    return false;
                project_index = i;
                break;
            }
        }

        const auto archive_metadata_start = ModelImportClock::now();
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=ARCHIVE_METADATA START entries=" << num_entries;

        // we then loop again the entries to read other files stored in the archive
        for (mz_uint i = 0; i < num_entries; ++i) {
            if (mz_zip_reader_file_stat(&archive, i, &stat)) {

                //BBS progress point
                if (proFn) {
                    proFn(IMPORT_STAGE_EXTRACT, i, num_entries, cb_cancel);
                    if (cb_cancel)
                        return false;
                }

                const std::string name = ThreeMFArchive::package_name(stat.m_filename);

                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format("extract %1%th file %2%, total=%3%")%(i+1)%name%num_entries;

                if (boost::algorithm::iequals(name, BBS_LAYER_HEIGHTS_PROFILE_FILE)) {
                    // extract slic3r layer heights profile file
                    _extract_layer_heights_profile_config_from_archive(archive, stat);
                }
                else
                if (boost::algorithm::iequals(name, LAYER_CONFIG_RANGES_FILE)) {
                    // extract slic3r layer config ranges file
                    _extract_layer_config_ranges_from_archive(archive, stat, config_substitutions);
                }
                else if (boost::algorithm::iequals(name, BRIM_EAR_POINTS_FILE)) {
                    _extract_brim_ear_points_from_archive(archive, stat);
                }
                //BBS: disable SLA related files currently
                /*else if (boost::algorithm::iequals(name, SLA_SUPPORT_POINTS_FILE)) {
                    // extract sla support points file
                    _extract_sla_support_points_from_archive(archive, stat);
                }
                else if (boost::algorithm::iequals(name, SLA_DRAIN_HOLES_FILE)) {
                    // extract sla support points file
                    _extract_sla_drain_holes_from_archive(archive, stat);
                }*/
                //BBS: project setting file
                //if (!dont_load_config && boost::algorithm::iequals(name, BBS_PRINT_CONFIG_FILE)) {
                    // extract slic3r print config file
                //    _extract_print_config_from_archive(archive, stat, config, config_substitutions, filename);
                //} else
                if (dont_load_config && m_load_model && m_model_filaments && boost::iequals(name, BBS_PROJECT_CONFIG_FILE)) {
                    // Model-only import must not install the source project's settings or presets.
                    if (stat.m_uncomp_size > 0 && stat.m_uncomp_size <= 64ull * 1024 * 1024) {
                        std::string settings(size_t(stat.m_uncomp_size), '\0');
                        if (mz_zip_reader_extract_to_mem(&archive, i, settings.data(), settings.size(), 0))
                            *m_model_filaments = ModelOnlyFilamentMap::from_project_settings(settings);
                    }
                }
                else if (!dont_load_config && boost::algorithm::iequals(name, BBS_PROJECT_CONFIG_FILE)) {
                    if (i == project_index)
                        continue;
                    // extract slic3r print config file
                    if (!_extract_project_config_from_archive(archive, stat, config, config_substitutions, model))
                        return false;
                }
                else if (boost::algorithm::iequals(name, CUT_INFORMATION_FILE)) {
                    // extract object cut info
                    _extract_cut_information_from_archive(archive, stat, config_substitutions);
                }
                //BBS: project embedded presets
                else if (!dont_load_config && boost::algorithm::istarts_with(name, PROJECT_EMBEDDED_PRINT_PRESETS_FILE)) {
                    // extract slic3r layer config ranges file
                    _extract_project_embedded_presets_from_archive(archive, stat, project_presets, model, Preset::TYPE_PRINT, false);
                }
                else if (!dont_load_config && boost::algorithm::istarts_with(name, PROJECT_EMBEDDED_SLICE_PRESETS_FILE)) {
                    // extract slic3r layer config ranges file
                    _extract_project_embedded_presets_from_archive(archive, stat, project_presets, model, Preset::TYPE_PRINT);
                }
                else if (!dont_load_config && boost::algorithm::istarts_with(name, PROJECT_EMBEDDED_FILAMENT_PRESETS_FILE)) {
                    // extract slic3r layer config ranges file
                    _extract_project_embedded_presets_from_archive(archive, stat, project_presets, model, Preset::TYPE_FILAMENT);
                }
                else if (!dont_load_config && boost::algorithm::istarts_with(name, PROJECT_EMBEDDED_PRINTER_PRESETS_FILE)) {
                    // extract slic3r layer config ranges file
                    _extract_project_embedded_presets_from_archive(archive, stat, project_presets, model, Preset::TYPE_PRINTER);
                }
                else if (!dont_load_config && boost::algorithm::iequals(name, CUSTOM_GCODE_PER_PRINT_Z_FILE)) {
                    // extract slic3r layer config ranges file
                    try{
                        _extract_custom_gcode_per_print_z_from_archive(archive, stat);
                    } catch (const std::exception &e) {}
                }
                else if (boost::algorithm::iequals(name, BBS_MODEL_CONFIG_FILE)) {
                    // extract slic3r model config file
                    if (!_extract_xml_from_archive(archive, stat, _handle_start_config_xml_element, _handle_end_config_xml_element)) {
                        add_error("Archive does not contain a valid model config");
                        return false;
                    }
                }
                else if (_is_svg_shape_file(name)) {
                    _extract_embossed_svg_shape_file(name, archive, stat);
                }
                else if (!dont_load_config && boost::algorithm::iequals(name, SLICE_INFO_CONFIG_FILE)) {
                    m_parsing_slice_info = true;
                    //extract slice info from archive
                    _extract_xml_from_archive(archive, stat, _handle_start_config_xml_element, _handle_end_config_xml_element);
                    m_parsing_slice_info = false;
                }
                else if (!dont_load_config && boost::algorithm::iequals(name, ASSEMBLY_TREE_FILE)) {
                    _extract_assembly_tree_from_archive(archive, stat);
                }
                else if (!dont_load_config && boost::algorithm::iequals(name, ASSEMBLY_STEP_JSON_FILE)) {
                    _extract_assembly_steps_json_from_archive(archive, stat);
                }
                else if (!dont_load_config && boost::algorithm::iequals(name, ASSEMBLY_MODEL_FILE)) {
                    _extract_assembly_model_from_archive(archive, stat);
                }
                else if (boost::algorithm::istarts_with(name, AUXILIARY_DIR)) {
                    if (m_load_aux && !m_load_restore &&
                        !_extract_file_from_archive(archive, stat, entry_paths[i], AUXILIARY_DIR))
                        return false;
                }
                else if (!dont_load_config && boost::algorithm::istarts_with(name, METADATA_DIR) &&
                         (boost::algorithm::iends_with(name, GCODE_EXTENSION) ||
                          boost::algorithm::iends_with(name, THUMBNAIL_EXTENSION) ||
                          boost::algorithm::iends_with(name, CALIBRATION_INFO_EXTENSION))) {
                    if (!_extract_file_from_archive(archive, stat, entry_paths[i], METADATA_DIR))
                        return false;
                }
                else {
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", %1% skipped, already parsed or a directory or not supported\n")%name;
                }
            }
        }

        // Texture resources are package parts, while ModelVolume instances are built only
        // after this archive pass. Decode referenced PNG tape here and publish it later,
        // atomically, only for volumes carrying the CP ImageTexture source marker.
        _load_referenced_texture_images(archive);
        lock.close();

        BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=ARCHIVE_METADATA END elapsed_ms="
                                   << model_import_elapsed_ms(archive_metadata_start)
                                   << " entries=" << num_entries;

        const auto model_assembly_start = ModelImportClock::now();
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=MODEL_ASSEMBLY START objects=" << m_objects.size();

        if (!m_is_bbl_3mf) {
            // if the 3mf was not produced by CrealityPrint and there is more than one instance,
            // split the object in as many objects as instances
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", found 3mf from other vendor, split as instance");
            for (const IdToModelObjectMap::value_type& object : m_objects) {
                if (object.second >= int(m_model->objects.size())) {
                    add_error("3rd 3mf, invalid object, id: "+std::to_string(object.first.second));
                    return false;
                }
                ModelObject* model_object = m_model->objects[object.second];
                if (model_object->instances.size() > 1) {
                    IdToCurrentObjectMap::const_iterator current_object = m_current_objects.find(object.first);
                    if (current_object == m_current_objects.end()) {
                        add_error("3rd 3mf, can not find object, id " + std::to_string(object.first.second));
                        return false;
                    }
                    std::vector<Component> object_id_list;
                    _generate_current_object_list(object_id_list, object.first, m_current_objects);

                    ObjectMetadata::VolumeMetadataList volumes;
                    ObjectMetadata::VolumeMetadataList* volumes_ptr = nullptr;

                    for (int k = 0; k < object_id_list.size(); k++)
                    {
                        Id object_id = object_id_list[k].object_id;
                        volumes.emplace_back(object_id.second);
                    }

                    // select as volumes
                    volumes_ptr = &volumes;

                    // for each instance after the 1st, create a new model object containing only that instance
                    // and copy into it the geometry
                    while (model_object->instances.size() > 1) {
                        ModelObject* new_model_object = m_model->add_object(*model_object);
                        new_model_object->clear_instances();
                        new_model_object->add_instance(*model_object->instances.back());
                        model_object->delete_last_instance();
                        if (!_generate_volumes_new(*new_model_object, object_id_list, *volumes_ptr, config_substitutions))
                            return false;
                    }
                }
            }
        }

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", process group colors, size %1%\n")%m_group_id_to_color.size();
        using ColorKey = std::pair<int, int>;
        std::map<ColorKey, int> color_group_index_to_extruder_id_map;
        std::map<std::string, int> color_to_extruder_id_map;
        int extruder_id = 0;
        for (const auto &group : m_group_id_to_color) {
            if (m_is_bbl_3mf) {
                // Preserve the existing project-file behavior: the last color in a group wins.
                if (!group.second.empty()) {
                    auto inserted = color_to_extruder_id_map.emplace(group.second.back(), extruder_id + 1);
                    if (inserted.second)
                        ++extruder_id;
                    color_group_index_to_extruder_id_map[{group.first, 0}] = inserted.first->second;
                }
                continue;
            }
            for (size_t index = 0; index < group.second.size(); ++index) {
                const std::string &color = group.second[index];
                auto inserted = color_to_extruder_id_map.emplace(color, extruder_id + 1);
                if (inserted.second)
                    ++extruder_id;
                color_group_index_to_extruder_id_map[{group.first, int(index)}] = inserted.first->second;
            }
        }

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", begin to assemble objects, size %1%\n")%m_objects.size();
        //only load objects in plate_id
        PlateData* current_plate_data = nullptr;
        if ((plate_id > 0) && (plate_id <= m_plater_data.size())) {
            std::map<int, PlateData*>::iterator it =m_plater_data.find(plate_id);
            if (it != m_plater_data.end()) {
                current_plate_data = it->second;
            }
        }
        for (const IdToModelObjectMap::value_type& object : m_objects) {
            if (object.second >= int(m_model->objects.size())) {
                add_error("invalid object, id: "+std::to_string(object.first.second));
                return false;
            }
            if (current_plate_data) {
                std::map<int, std::pair<int, int>>::iterator it = current_plate_data->obj_inst_map.find(object.first.second);
                if (it == current_plate_data->obj_inst_map.end()) {
                    //not in current plate, skip
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", could not find object %1% in plate %2%, skip it\n")%object.first.second %plate_id;
                    continue;
                }
            }
            ModelObject* model_object = m_model->objects[object.second];
            /*IdToGeometryMap::const_iterator obj_geometry = m_geometries.find(object.first);
            if (obj_geometry == m_geometries.end()) {
                add_error("Unable to find object geometry");
                return false;
            }*/

            // m_layer_heights_profiles are indexed by a 1 based model object index.
            int object_id = object.second+1;
            if(m_is_oldcreality_3mf)
                object_id = object.first.second;
            IdToLayerHeightsProfileMap::iterator obj_layer_heights_profile = m_layer_heights_profiles.find(object_id);
            if (obj_layer_heights_profile != m_layer_heights_profiles.end())
                model_object->layer_height_profile.set(std::move(obj_layer_heights_profile->second));

            // m_layer_config_ranges are indexed by a 1 based model object index.
            IdToLayerConfigRangesMap::iterator obj_layer_config_ranges = m_layer_config_ranges.find(object.second + 1);
            if (obj_layer_config_ranges != m_layer_config_ranges.end())
                model_object->layer_config_ranges = std::move(obj_layer_config_ranges->second);

            IdToBrimPointsMap::iterator obj_brim_points = m_brim_ear_points.find(object.second + 1);
            if (obj_brim_points != m_brim_ear_points.end())
                model_object->brim_points = std::move(obj_brim_points->second);

            // m_sla_support_points are indexed by a 1 based model object index.
            /*IdToSlaSupportPointsMap::iterator obj_sla_support_points = m_sla_support_points.find(object.second + 1);
            if (obj_sla_support_points != m_sla_support_points.end() && !obj_sla_support_points->second.empty()) {
                model_object->sla_support_points = std::move(obj_sla_support_points->second);
                model_object->sla_points_status = sla::PointsStatus::UserModified;
            }

            IdToSlaDrainHolesMap::iterator obj_drain_holes = m_sla_drain_holes.find(object.second + 1);
            if (obj_drain_holes != m_sla_drain_holes.end() && !obj_drain_holes->second.empty()) {
                model_object->sla_drain_holes = std::move(obj_drain_holes->second);
            }*/

            std::vector<Component> object_id_list;
            _generate_current_object_list(object_id_list, object.first, m_current_objects);

            ObjectMetadata::VolumeMetadataList volumes;
            ObjectMetadata::VolumeMetadataList* volumes_ptr = nullptr;

            IdToMetadataMap::iterator obj_metadata = m_objects_metadata.find(object.first.second);
            if (obj_metadata != m_objects_metadata.end()) {
                // config data has been found, this model was saved using slic3r pe

                // apply object's name and config data
                for (Metadata& metadata : obj_metadata->second.metadata) {
                    if (metadata.key == "name")
                        model_object->name = metadata.value;
                    //BBS: add module name
                    else if (metadata.key == "module")
                        model_object->module_name = metadata.value;
                    else
                        load_local_parameter(model_object->config, metadata.key, metadata.value, config_substitutions,
                                             m_legacy_project, &config);
                }

                model_object->from_loaded_id = object.first.second;

                // select object's detected volumes
                volumes_ptr = &obj_metadata->second.volumes;
            }
            else {
                // config data not found, this model was not saved using slic3r pe

                // add the entire geometry as the single volume to generate
                //volumes.emplace_back(0, (int)obj_geometry->second.triangles.size() - 1);
                for (int k = 0; k < object_id_list.size(); k++)
                {
                    Id object_id = object_id_list[k].object_id;
                    volumes.emplace_back(object_id.second);
                }

                IdToCurrentObjectMap::const_iterator current_object = m_current_objects.find(object.first);
                if (current_object != m_current_objects.end()) {
                    // get name
                    if (!current_object->second.name.empty())
                        model_object->name = current_object->second.name;
                    else
                        model_object->name = "Object_"+std::to_string(object.second+1);

                    // get color
                    auto extruder_itor = color_group_index_to_extruder_id_map.find({current_object->second.pid,
                        m_is_bbl_3mf ? 0 : current_object->second.pindex});
                    if (extruder_itor != color_group_index_to_extruder_id_map.end()) {
                        model_object->config.set_key_value("extruder", new ConfigOptionInt(extruder_itor->second));
                    }
                }

                // select as volumes
                volumes_ptr = &volumes;
            }

            if (!_generate_volumes_new(*model_object, object_id_list, *volumes_ptr, config_substitutions))
                return false;

            // Apply cut information for object if any was loaded
            // m_cut_object_ids are indexed by a 1 based model object index.
            IdToCutObjectInfoMap::iterator cut_object_info = m_cut_object_infos.find(object.second + 1);
            if (cut_object_info != m_cut_object_infos.end()) {
                model_object->cut_id = cut_object_info->second.id;
                int vol_cnt = int(model_object->volumes.size());
                for (auto connector : cut_object_info->second.connectors) {
                    if (connector.volume_id < 0 || connector.volume_id >= vol_cnt) {
                        add_error("Invalid connector is found");
                        continue;
                    }
                    model_object->volumes[connector.volume_id]->cut_info =
                        ModelVolume::CutInfo(CutConnectorType(connector.type), connector.r_tolerance, connector.h_tolerance, true);
                }
            }
        }

        BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=MODEL_ASSEMBLY END elapsed_ms="
                                   << model_import_elapsed_ms(model_assembly_start)
                                   << " objects=" << model.objects.size();

        const auto model_postprocess_start = ModelImportClock::now();
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=MODEL_POSTPROCESS START";

        // model_settings.config is parsed before volumes are generated, so replay per-volume
        // assembly transforms only after the ModelObject volume lists are complete.
        for (const PendingVolumeAssemble &entry : m_pending_volume_assemble) {
            if (entry.model_object_index < 0 || entry.model_object_index >= int(m_model->objects.size()))
                continue;
            ModelObject *object = m_model->objects[entry.model_object_index];
            if (object == nullptr || entry.volume_id < 0 || entry.volume_id >= int(object->volumes.size()))
                continue;
            object->volumes[entry.volume_id]->set_assemble_from_transform(entry.transform);
        }
        m_pending_volume_assemble.clear();

        // If instances contain a single volume, the volume offset should be 0,0,0
        // This equals to say that instance world position and volume world position should match
        // Correct all instances/volumes for which this does not hold
        for (int obj_id = 0; obj_id < int(model.objects.size()); ++obj_id) {
            ModelObject *o = model.objects[obj_id];
            if (o->volumes.size() == 1) {
                ModelVolume *                           v                 = o->volumes.front();
                const Slic3r::Geometry::Transformation &first_inst_trafo  = o->instances.front()->get_transformation();
                const Vec3d                             world_vol_offset  = (first_inst_trafo * v->get_transformation()).get_offset();
                const Vec3d                             world_inst_offset = first_inst_trafo.get_offset();

                if (!world_vol_offset.isApprox(world_inst_offset)) {
                    const Slic3r::Geometry::Transformation &vol_trafo = v->get_transformation();
                    for (int inst_id = 0; inst_id < int(o->instances.size()); ++inst_id) {
                        ModelInstance *                         i          = o->instances[inst_id];
                        const Slic3r::Geometry::Transformation &inst_trafo = i->get_transformation();
                        i->set_offset((inst_trafo * vol_trafo).get_offset());
                    }
                    v->set_offset(Vec3d::Zero());
                }
            }
        }

        // Inspect source metadata before filling missing source paths below.
        if (m_load_model && is_creality_print_73(m_creality_config_info, model_info))
            migrate_creality_73_assembly(model);

        int object_idx = 0;
        for (ModelObject* o : model.objects) {
            int volume_idx = 0;
            for (ModelVolume* v : o->volumes) {
                if (v->source.input_file.empty() && v->type() == ModelVolumeType::MODEL_PART) {
                    v->source.input_file = filename;
                    if (v->source.volume_idx == -1)
                        v->source.volume_idx = volume_idx;
                    if (v->source.object_idx == -1)
                        v->source.object_idx = object_idx;
                }
                ++volume_idx;
            }
            ++object_idx;
        }

        // Object, modifier and layer-range overrides are read directly from XML,
        // bypassing DynamicPrintConfig's composite legacy conversion.
        auto migrate_skeleton_density = [](ModelConfig& local_config) {
            if (!local_config.has("minimum_skeleton_infill_density"))
                if (const auto* density = local_config.option("skeleton_infill_density"))
                    local_config.set_key_value("minimum_skeleton_infill_density", density->clone());
        };
        for (ModelObject* object : model.objects) {
            migrate_skeleton_density(object->config);
            for (auto& range : object->layer_config_ranges)
                migrate_skeleton_density(range.second);
            for (ModelVolume* volume : object->volumes)
                migrate_skeleton_density(volume->config);
        }

        if (m_migrate_legacy_role_filament_defaults) {
            const size_t migrated_configs = migrate_legacy_role_filament_defaults(model);
            if (migrated_configs != 0)
                BOOST_LOG_TRIVIAL(info) << "3mf role filament migration: migrated " << migrated_configs << " object/range/volume config(s)";
        }

        const ProjectFilamentIdInfo filament_id_info = filament_id_info_from_project_config(config);
        if (is_legacy_creality_project() && !has_nozzle_type_parameters(config) && !filament_id_info.preserve_runtime_references) {
            repair_legacy_print_sequences(config, filament_id_info.max_sequence_id);
            for (const auto &plate : m_plater_data)
                repair_legacy_print_sequences(plate.second->config, filament_id_info.max_sequence_id);
        }
        if (!filament_id_info.preserve_runtime_references) {
            if (model_uses_mappable_legacy_filament_ids(model, filament_id_info)) {
                remap_legacy_filament_ids(model, filament_id_info);
                BOOST_LOG_TRIVIAL(info) << "3mf mixed filament IDs migrated from legacy auto-generated ordering";
            }
            if (m_load_config && m_bambuslicer_generator_version &&
                m_bambuslicer_generator_version->maj() > 0 && m_bambuslicer_generator_version->maj() < 8)
                repair_legacy_layer_changes(model, filament_id_info);
            const int max_filament_id = filament_id_info.max_filament_id;
            for (ModelObject* mo : m_model->objects) {
                const ConfigOptionInt* extruder_opt = dynamic_cast<const ConfigOptionInt*>(mo->config.option("extruder"));
                int extruder_id = 0;
                if (extruder_opt != nullptr)
                    extruder_id = extruder_opt->getInt();
                BOOST_LOG_TRIVIAL(warning) << "MF_DEBUG: read - extruder_id=" << extruder_id << ", max_filament_id=" << max_filament_id;
                if (extruder_id == 0 || extruder_id > max_filament_id)
                    mo->config.set_key_value("extruder", new ConfigOptionInt(0));

                if (mo->volumes.size() == 1) {
                    mo->volumes[0]->config.erase("extruder");
                }
                else {
                    for (ModelVolume* mv : mo->volumes) {
                        const ConfigOptionInt* vol_extruder_opt = dynamic_cast<const ConfigOptionInt*>(mv->config.option("extruder"));
                        if (vol_extruder_opt == nullptr)
                            continue;

                        if (vol_extruder_opt->getInt() == 0)
                            mv->config.erase("extruder");
                        else if (vol_extruder_opt->getInt() > max_filament_id)
                            mv->config.set_key_value("extruder", new ConfigOptionInt(0));
                    }
                }
            }
        }

        BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=MODEL_POSTPROCESS END elapsed_ms="
                                   << model_import_elapsed_ms(model_postprocess_start);

        const auto plate_data_start = ModelImportClock::now();
        if constexpr (kDetailed3mfImportTimingLogs)
            BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=PLATE_DATA START plates=" << m_plater_data.size();

//        // fixes the min z of the model if negative
//        model.adjust_min_z();

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format("import 3mf IMPORT_STAGE_LOADING_PLATES, m_plater_data size %1%, m_backup_path %2%\n")%m_plater_data.size() %m_backup_path;
        if (proFn) {
            proFn(IMPORT_STAGE_LOADING_PLATES, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        // Count assigned colors per plate, not the project's available material slots.
        bool migrate_flush = m_legacy_project && m_legacy_flush_schema && !m_load_restore &&
                             is_creality_print_73(m_creality_config_info, model_info) && is_73_automatic_flush_process(config);
        bool multicolor_plate = false;

        //BBS: load the plate info into plate_data_list
        std::map<int, PlateData*>::iterator it = m_plater_data.begin();
        plate_data_list.clear();
        plate_data_list.reserve(m_plater_data.size());
        for (unsigned int i = 0; i < m_plater_data.size(); i++)
        {
            PlateData* plate = new PlateData();
            plate_data_list.push_back(plate);
        }
        while (it != m_plater_data.end())
        {
            if (it->first > m_plater_data.size())
            {
                add_error("invalid plate index");
                return false;
            }
            plate_data_list[it->first-1]->locked = it->second->locked;
            plate_data_list[it->first-1]->plate_index = it->second->plate_index-1;
            plate_data_list[it->first-1]->plate_name = it->second->plate_name;
            plate_data_list[it->first-1]->obj_inst_map = it->second->obj_inst_map;
            plate_data_list[it->first-1]->source_filament_maps = it->second->source_filament_maps;
            plate_data_list[it->first-1]->source_nozzles = m_source_nozzles;
            plate_data_list[it->first-1]->gcode_file = (m_load_restore || it->second->gcode_file.empty()) ? it->second->gcode_file : m_backup_path + "/" + it->second->gcode_file;
            plate_data_list[it->first-1]->gcode_prediction = it->second->gcode_prediction;
            plate_data_list[it->first-1]->gcode_weight = it->second->gcode_weight;
            plate_data_list[it->first-1]->toolpath_outside = it->second->toolpath_outside;
            plate_data_list[it->first-1]->is_support_used = it->second->is_support_used;
            plate_data_list[it->first-1]->is_label_object_enabled = it->second->is_label_object_enabled;
            plate_data_list[it->first-1]->slice_filaments_info = it->second->slice_filaments_info;
            plate_data_list[it->first-1]->skipped_objects = it->second->skipped_objects;
            plate_data_list[it->first-1]->warnings = it->second->warnings;
            plate_data_list[it->first-1]->thumbnail_file = (m_load_restore || it->second->thumbnail_file.empty()) ? it->second->thumbnail_file : m_backup_path + "/" + it->second->thumbnail_file;
            //plate_data_list[it->first-1]->pattern_file = (m_load_restore || it->second->pattern_file.empty()) ? it->second->pattern_file : m_backup_path + "/" + it->second->pattern_file;
            plate_data_list[it->first-1]->no_light_thumbnail_file = (m_load_restore || it->second->no_light_thumbnail_file.empty()) ? it->second->no_light_thumbnail_file : m_backup_path + "/" + it->second->no_light_thumbnail_file;
            plate_data_list[it->first-1]->top_file = (m_load_restore || it->second->top_file.empty()) ? it->second->top_file : m_backup_path + "/" + it->second->top_file;
            plate_data_list[it->first-1]->pick_file = (m_load_restore || it->second->pick_file.empty()) ? it->second->pick_file : m_backup_path + "/" + it->second->pick_file;
            plate_data_list[it->first-1]->pattern_bbox_file = (m_load_restore || it->second->pattern_bbox_file.empty()) ? it->second->pattern_bbox_file : m_backup_path + "/" + it->second->pattern_bbox_file;
            plate_data_list[it->first-1]->config = it->second->config;

            current_plate_data = plate_data_list[it->first - 1];
            std::set<int> plate_filaments;
            if (migrate_flush && has_local_flush_options(current_plate_data->config))
                migrate_flush = false;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", plate %1%, thumbnail_file=%2%, no_light_thumbnail_file=%3%")%it->first %plate_data_list[it->first-1]->thumbnail_file %plate_data_list[it->first-1]->no_light_thumbnail_file;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", top_thumbnail_file=%1%, pick_thumbnail_file=%2%")%plate_data_list[it->first-1]->top_file %plate_data_list[it->first-1]->pick_file;
            it++;

            //update the arrange order
            std::map<int, std::pair<int, int>>::iterator map_it = current_plate_data->obj_inst_map.begin();
            while (map_it != current_plate_data->obj_inst_map.end()) {
                int obj_index, obj_id = map_it->first, inst_index = map_it->second.first;
                IndexToPathMap::iterator index_iter = m_index_paths.find(obj_id);
                if (index_iter == m_index_paths.end()) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__
                        << boost::format(", can not find object from plate's obj_map, id=%1%, skip this object")%obj_id;
                    map_it++;
                    continue;
                }
                Id temp_id = std::make_pair(index_iter->second, index_iter->first);
                IdToModelObjectMap::iterator object_item = m_objects.find(temp_id);
                if (object_item == m_objects.end()) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__
                        << boost::format(", can not find object from plate's obj_map, ID <%1%, %2%>, skip this object")%index_iter->second %index_iter->first;
                    map_it++;
                    continue;
                }
                obj_index = object_item->second;

                if (obj_index >= m_model->objects.size()) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__ << boost::format("invalid object id %1%\n")%obj_index;
                    map_it++;
                    continue;
                }
                ModelObject* obj =  m_model->objects[obj_index];
                if (inst_index >= obj->instances.size()) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__ << boost::format("invalid instance id %1%\n")%inst_index;
                    map_it++;
                    continue;
                }
                ModelInstance* inst =  obj->instances[inst_index];
                inst->loaded_id = map_it->second.second;
                if (migrate_flush && obj->printable && inst->printable) {
                    if (has_local_flush_options(obj->config.get()))
                        migrate_flush = false;
                    for (const ModelVolume *volume : obj->volumes) {
                        if (has_local_flush_options(volume->config.get()))
                            migrate_flush = false;
                        if (volume->is_model_part()) {
                            const auto ids = volume->get_extruders();
                            plate_filaments.insert(ids.begin(), ids.end());
                        }
                    }
                }
                map_it++;
            }
            if (migrate_flush && is_73_multicolor_plate(config, plate_filaments))
                multicolor_plate = true;
        }
        if (migrate_flush && multicolor_plate)
            migrate_73_automatic_flush(config, *m_legacy_project);

        if ((plate_id > 0) && (plate_id <= m_plater_data.size())) {
            //remove the no need objects
            std::vector<size_t> delete_ids;
            for (int index = 0; index < m_model->objects.size(); index++) {
                ModelObject* obj =  m_model->objects[index];
                if (obj->volumes.size() == 0) {
                    //remove this model objects
                    delete_ids.push_back(index);
                }
            }

            for (int index = delete_ids.size() - 1; index >= 0; index--)
                m_model->delete_object(delete_ids[index]);
        }

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format("import 3mf IMPORT_STAGE_FINISH\n");
        if (proFn) {
            proFn(IMPORT_STAGE_FINISH, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=3 parent=BBS_3MF_IMPORT_TOTAL stage=PLATE_DATA END elapsed_ms="
                                   << model_import_elapsed_ms(plate_data_start)
                                   << " plates=" << plate_data_list.size();
        BOOST_LOG_TRIVIAL(warning) << "[MODEL_IMPORT_TIMING] level=2 parent=FORMAT_LOAD stage=BBS_3MF_IMPORT_TOTAL END elapsed_ms="
                                   << model_import_elapsed_ms(import_total_start)
                                   << " objects=" << model.objects.size()
                                   << " plates=" << plate_data_list.size();

        return true;
    }


    struct parser_state
    {
        bool in_build = false;
        bool has_valid_objectid = false;
    };

    static void XMLCALL start_element_handler(void* userData, const XML_Char* name, const XML_Char** attrs)
    {
        auto* state = static_cast<parser_state*>(userData);
        if(!state)
            return ;

        if (strcmp(name, "build") == 0)
        {
            state->in_build = true;
        }
        else if (state->in_build && strcmp(name, "item") == 0)
        {
            if(!attrs)
                return ;
            for (int i = 0; attrs[i] && attrs[i + 1]; i += 2)
            {
                if ((strcmp(attrs[i], "objectid") == 0) && (attrs[i + 1]) && (attrs[i + 1][0] != '\0'))
                {
                    state->has_valid_objectid = true;
                    break;
                }
            }
        }
    }

    static void XMLCALL end_element_handler(void* userData, const XML_Char* name)
    {
        auto* state = static_cast<parser_state*>(userData);

        if (strcmp(name, "build") == 0)
        {
            state->in_build = false;
        }
    }

    bool _BBS_3MF_Importer::check_3mf_model_config(const std::string& filename)
    {
        // 1. 初始化ZIP读取器
        mz_zip_archive archive;
        mz_zip_zero_struct(&archive);

        struct ZipCloser
        {
            mz_zip_archive* archive;
            ~ZipCloser()
            {
                if (archive) mz_zip_reader_end(archive);
            }
        } closer{ &archive };

        //if (!mz_zip_reader_init_file(&archive, filename1.c_str(), 0))

        if (!open_zip_reader(&archive, filename))
        {
            return false;
        }

        // 2. 检查Metadata文件夹
        bool has_metadata = false;
        mz_uint num_entries = mz_zip_reader_get_num_files(&archive);

        for (mz_uint i = 0; i < num_entries; ++i)
        {
            mz_zip_archive_file_stat stat;
            if (mz_zip_reader_file_stat(&archive, i, &stat))
            {
                const std::string entry_name = ThreeMFArchive::package_name(stat.m_filename);
                if (boost::algorithm::istarts_with(entry_name, "Metadata/"))
                {
                    has_metadata = true;
                    break;
                }
            }
        }

        // 3. 检查3dmodel.model文件
        const char* model_file = "3D/3dmodel.model";
        int file_index = ThreeMFArchive::locate_part(archive, model_file);
        if (file_index < 0)
        {
            close_zip_reader(&archive);
            return false;
        }

        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&archive, file_index, &stat))
        {
            close_zip_reader(&archive);
            return false;
        }

        // 4. XML解析
        XML_Parser parser = XML_ParserCreate(nullptr);
        if (!parser)
        {
            close_zip_reader(&archive);
            return false;
        }

        struct ParserCloser
        {
            XML_Parser parser;
            ~ParserCloser()
            {
                if (parser) XML_ParserFree(parser);
            }
        } parser_closer{ parser };

        parser_state state;
        XML_SetUserData(parser, &state);
        XML_SetElementHandler(parser, start_element_handler, end_element_handler);

        // 检查解压大小是否合理,不超过 XML_Parser 的限制
        if ((stat.m_uncomp_size <= 0) || (stat.m_uncomp_size > 100 * 1024 * 1024) || (stat.m_uncomp_size > INT_MAX))
        {  
            close_zip_reader(&archive);
            return false;
        }

        void* buffer = XML_GetBuffer(parser, (int)stat.m_uncomp_size);
        if (!buffer)
        {
            close_zip_reader(&archive);
            return false;
        }

        if (!mz_zip_reader_extract_to_mem(&archive, stat.m_file_index,
            buffer, (size_t)stat.m_uncomp_size, 0))
        {
            close_zip_reader(&archive);
            return false;
        }

        if (!XML_ParseBuffer(parser, (int)stat.m_uncomp_size, 1))
        {
            close_zip_reader(&archive);
            return false;
        }
        close_zip_reader(&archive);
        return has_metadata && state.has_valid_objectid;
    }

    bool _BBS_3MF_Importer::_is_svg_shape_file(const std::string &name) const { 
        return boost::starts_with(name, MODEL_FOLDER) && boost::ends_with(name, ".svg");
    }

    bool _BBS_3MF_Importer::_extract_from_archive(mz_zip_archive& archive, std::string const & path, std::function<bool (mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)> extract, bool restore)
    {
        mz_uint num_entries = mz_zip_reader_get_num_files(&archive);
        mz_zip_archive_file_stat stat;
        std::string path2 = path;
        if (!path2.empty() && path2.front() == '/') path2.erase(0, 1);
        path2 = ThreeMFArchive::package_name(path2);
        // try utf8 encoding
        int index = ThreeMFArchive::locate_part(archive, path2);
        if (index < 0) {
            // try native encoding
            std::string native_path = encode_path(path2.c_str());
            index = ThreeMFArchive::locate_part(archive, native_path);
        }
        if (index < 0) {
            // Try the complete, bounds-checked Unicode path extra field.
            std::string unicode;
            for (mz_uint i = 0; i < num_entries; ++i) {
                if (mz_zip_reader_file_stat(&archive, i, &stat) &&
                    ThreeMFArchive::central_unicode_path(archive, stat, unicode) &&
                    !unicode.empty() && path2 == ThreeMFArchive::package_name(unicode)) {
                    index = i;
                    break;
                }
            }
        }
        if (index < 0 || !mz_zip_reader_file_stat(&archive, index, &stat)) {
            if (restore) {
                std::vector<std::string> paths = {m_backup_path + path};
                if (!m_origin_file.empty()) paths.push_back(m_origin_file);
                for (auto & path2 : paths) {
                    bool result = false;
                    if (boost::filesystem::exists(path2)) {
                        std::string effective_archive_path = path2;
                        if (path2 == m_origin_file) {
                            boost::unique_lock<boost::mutex> origin_lock(m_origin_restore_mutex);
                            if (!m_origin_restore_attempted) {
                                m_restored_origin = restore_dual_wall_3mf(m_origin_file);
                                m_origin_restore_attempted = true;
                            }
                            if (m_restored_origin)
                                effective_archive_path = m_restored_origin->path;
                        }
                        mz_zip_archive archive;
                        mz_zip_zero_struct(&archive);
                        if (open_zip_reader(&archive, effective_archive_path)) {
                            result = _extract_from_archive(archive, path, extract);
                            close_zip_reader(&archive);
                        }
                    }
                    if (result) return result;
                }
            }
            char error_buf[1024];
            ::snprintf(error_buf, 1024, "File %s not found from archive", path.c_str());
            add_error(error_buf);
            return false;
        }
        try
        {
            if (!extract(archive, stat)) {
                return false;
            }
        }
        catch (const std::exception& e)
        {
            // ensure the zip archive is closed and rethrow the exception
            add_error(e.what());
            return false;
        }
        return true;
    }

    bool _BBS_3MF_Importer::_extract_xml_from_archive(mz_zip_archive& archive, const std::string & path, XML_StartElementHandler start_handler, XML_EndElementHandler end_handler)
    {
        return _extract_from_archive(archive, path, [this, start_handler, end_handler](mz_zip_archive& archive, const mz_zip_archive_file_stat& stat) {
            return _extract_xml_from_archive(archive, stat, start_handler, end_handler);
        });
    }

    bool _BBS_3MF_Importer::_extract_xml_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, XML_StartElementHandler start_handler, XML_EndElementHandler end_handler)
    {
        if (stat.m_uncomp_size == 0) {
            add_error("Found invalid size");
            return false;
        }

        _destroy_xml_parser();

        m_xml_parser = XML_ParserCreate(nullptr);
        if (m_xml_parser == nullptr) {
            add_error("Unable to create parser");
            return false;
        }

        XML_SetUserData(m_xml_parser, (void*)this);
        XML_SetElementHandler(m_xml_parser, start_handler, end_handler);
        XML_SetCharacterDataHandler(m_xml_parser, _BBS_3MF_Importer::_handle_xml_characters);

        void* parser_buffer = XML_GetBuffer(m_xml_parser, (int)stat.m_uncomp_size);
        if (parser_buffer == nullptr) {
            add_error("Unable to create buffer");
            return false;
        }

        mz_bool res = mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, parser_buffer, (size_t)stat.m_uncomp_size, 0);
        if (res == 0) {
            add_error("Error while reading config data to buffer");
            return false;
        }

        const auto part_name = ThreeMFArchive::package_name(stat.m_filename);
        bool bNeedCheckModel = part_name == "3D/_rels/3dmodel.model.rels";
        bool bNeedCheckModelSetting = part_name == "Metadata/model_settings.config";
        bool bNeedCheckSliceInfo = part_name == "Metadata/slice_info.config";
        int datalen = (int)stat.m_uncomp_size;
        if (!XML_ParseBuffer(m_xml_parser, datalen, 1)) {
            if(bNeedCheckModel || bNeedCheckModelSetting || bNeedCheckSliceInfo)
            {
                std::string rels_content = std::string((const char*)parser_buffer, stat.m_uncomp_size);
                std::regex targetRegex;
                if(bNeedCheckModel)
                {
                    targetRegex = std::regex(R"(Target=\"([^\"]*)\")");
                }
                else if(bNeedCheckModelSetting)
                {
                    targetRegex = std::regex(R"(key=\"name\".*value=\"([^\"]*)\")");
                    m_objects_metadata.clear();
                }else if(bNeedCheckSliceInfo)
                {
                    //(value\s=\s.*(/\s)>)
                    targetRegex = std::regex(R"(value\s=(\s.*/\s)>)");
                }
                std::string          new_rels_content = rels_content;
                std::sregex_iterator iter(rels_content.begin(), rels_content.end(), targetRegex);
                auto end = std::sregex_iterator();
                size_t step = 0;
                while (iter != end) {
                    std::string content = (*iter)[1].str();
                    std::string newTarget = xml_escape(content);
                    if(bNeedCheckSliceInfo)
                    {
                        newTarget = content.substr(0,content.size()-1);
                    }
                    
                    auto pos = rels_content.find(content) + step;
                    if(pos != std::string::npos)
                    {
                        new_rels_content.replace(pos, content.size(), newTarget);
                    }
                    step += newTarget.size() - content.size();
                    ++iter;
                }
                XML_ParserFree(m_xml_parser);
                m_xml_parser = XML_ParserCreate(nullptr);
                 if (m_xml_parser == nullptr) {
                    add_error("Unable to create parser");
                    return false;
                }
                XML_SetUserData(m_xml_parser, (void*)this);
                XML_SetElementHandler(m_xml_parser, start_handler, end_handler);
                XML_SetCharacterDataHandler(m_xml_parser, _BBS_3MF_Importer::_handle_xml_characters);
                void* new_parser_buffer = XML_GetBuffer(m_xml_parser, (int)new_rels_content.size());
                memcpy(new_parser_buffer, new_rels_content.c_str(), new_rels_content.size());
                datalen = new_rels_content.size();
                if (XML_ParseBuffer(m_xml_parser, datalen, 1))
                {
                    return true;
                }
            }
            char error_buf[1024];
            ::snprintf(error_buf, 1024, "Error %s(%s) while parsing xml file at line %d",stat.m_filename, XML_ErrorString(XML_GetErrorCode(m_xml_parser)), (int)XML_GetCurrentLineNumber(m_xml_parser));
            add_error(error_buf);
            return false;
            
           
        }


        return true;
    }

    bool _BBS_3MF_Importer::_extract_model_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)
    {
        if (stat.m_uncomp_size == 0) {
            add_error("Found invalid size");
            return false;
        }

        _destroy_xml_parser();

        m_xml_parser = XML_ParserCreate(nullptr);
        if (m_xml_parser == nullptr) {
            add_error("Unable to create parser");
            return false;
        }

        XML_SetUserData(m_xml_parser, (void*)this);
        XML_SetElementHandler(m_xml_parser, _BBS_3MF_Importer::_handle_start_model_xml_element, _BBS_3MF_Importer::_handle_end_model_xml_element);
        XML_SetCharacterDataHandler(m_xml_parser, _BBS_3MF_Importer::_handle_xml_characters);

        struct CallbackData
        {
            XML_Parser& parser;
            _BBS_3MF_Importer& importer;
            const mz_zip_archive_file_stat& stat;

            CallbackData(XML_Parser& parser, _BBS_3MF_Importer& importer, const mz_zip_archive_file_stat& stat) : parser(parser), importer(importer), stat(stat) {}
        };

        CallbackData data(m_xml_parser, *this, stat);

        mz_bool res = 0;

        try
        {
            mz_file_write_func callback = [](void* pOpaque, mz_uint64 file_ofs, const void* pBuf, size_t n)->size_t {
                CallbackData* data = (CallbackData*)pOpaque;
                if (!XML_Parse(data->parser, (const char*)pBuf, (int)n, (file_ofs + n == data->stat.m_uncomp_size) ? 1 : 0) || data->importer.parse_error()) {
                    char error_buf[1024];
                    ::snprintf(error_buf, 1024, "Error (%s) while parsing '%s' at line %d", data->importer.parse_error_message(), data->stat.m_filename, (int)XML_GetCurrentLineNumber(data->parser));
                    throw Slic3r::FileIOError(error_buf);
                }
                return n;
            };
            void* opaque = &data;
            res = mz_zip_reader_extract_to_callback(&archive, stat.m_file_index, callback, opaque, 0);
        }
        catch (const version_error& e)
        {
            // rethrow the exception
            throw Slic3r::FileIOError(e.what());
        }
        catch (std::exception& e)
        {
            add_error(e.what());
            return false;
        }

        if (res == 0) {
            add_error("Error while extracting model data from zip archive");
            return false;
        }

        return true;
    }

    void _BBS_3MF_Importer::_extract_cut_information_from_archive(mz_zip_archive &archive, const mz_zip_archive_file_stat &stat, ConfigSubstitutionContext &config_substitutions)
    {
        if (stat.m_uncomp_size > 0) {
            std::string buffer((size_t)stat.m_uncomp_size, 0);
            mz_bool res = mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, (void *) buffer.data(), (size_t) stat.m_uncomp_size, 0);
            if (res == 0) {
                add_error("Error while reading cut information data to buffer");
                return;
            }

            std::istringstream iss(buffer); // wrap returned xml to istringstream
            pt::ptree objects_tree;
            pt::read_xml(iss, objects_tree);

            for (const auto& object : objects_tree.get_child("objects")) {
                pt::ptree object_tree = object.second;
                int obj_idx = object_tree.get<int>("<xmlattr>.id", -1);
                if (obj_idx <= 0) {
                    add_error("Found invalid object id");
                    continue;
                }

                IdToCutObjectInfoMap::iterator object_item = m_cut_object_infos.find(obj_idx);
                if (object_item != m_cut_object_infos.end()) {
                    add_error("Found duplicated cut_object_id");
                    continue;
                }

                CutObjectBase cut_id;
                std::vector<CutObjectInfo::Connector>  connectors;

                for (const auto& obj_cut_info : object_tree) {
                    if (obj_cut_info.first == "cut_id") {
                        pt::ptree cut_id_tree = obj_cut_info.second;
                        cut_id = CutObjectBase(ObjectID( cut_id_tree.get<size_t>("<xmlattr>.id")),
                                                         cut_id_tree.get<size_t>("<xmlattr>.check_sum"),
                                                         cut_id_tree.get<size_t>("<xmlattr>.connectors_cnt"));
                    }
                    if (obj_cut_info.first == "connectors") {
                        pt::ptree cut_connectors_tree = obj_cut_info.second;
                        for (const auto& cut_connector : cut_connectors_tree) {
                            if (cut_connector.first != "connector")
                                continue;
                            pt::ptree connector_tree = cut_connector.second;
                            CutObjectInfo::Connector connector = {connector_tree.get<int>("<xmlattr>.volume_id"),
                                                                  connector_tree.get<int>("<xmlattr>.type"),
                                                                  connector_tree.get<float>("<xmlattr>.r_tolerance"),
                                                                  connector_tree.get<float>("<xmlattr>.h_tolerance")};
                            connectors.emplace_back(connector);
                        }
                    }
                }

                CutObjectInfo cut_info {cut_id, connectors};
                m_cut_object_infos.insert({ obj_idx, cut_info });
            }
        }
    }

    void _BBS_3MF_Importer::_extract_print_config_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, DynamicPrintConfig& config, ConfigSubstitutionContext& config_substitutions, const std::string& archive_filename)
    {
        if (stat.m_uncomp_size > 0) {
            std::string buffer((size_t)stat.m_uncomp_size, 0);
            mz_bool res = mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, (void*)buffer.data(), (size_t)stat.m_uncomp_size, 0);
            if (res == 0) {
                add_error("Error while reading config data to buffer");
                return;
            }
            ConfigBase::load_from_gcode_string_legacy(config, buffer.data(), config_substitutions);
            validate_project_filament_constraints(config);
        }
    }

    //BBS: extract project config from json files
    bool _BBS_3MF_Importer::_extract_project_config_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, DynamicPrintConfig& config, ConfigSubstitutionContext& config_substitutions, Model& model)
    {
        if (stat.m_uncomp_size > 0) {
            const std::string& temp_path = model.get_backup_path();

            const std::string dest_file = temp_path + "/_temp_3.config";
            const bool res = ThreeMFArchive::extract(archive, stat.m_file_index, temp_path, "_temp_3.config");
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", extract  %1% from 3mf %2%, ret %3%\n") % dest_file % stat.m_filename % res;
            if (res == 0) {
                add_error("Error while extract project config file to file");
                return false;
            }
            std::map<std::string, std::string> key_values;
            std::string reason;
            // Rewrite Bambu Studio mixed-filament keys into Creality's mixed_filament_definitions before load_from_json.
            // No-op for Creality-saved 3mfs and for files without mixed slots.
            normalize_bambu_mixed_filaments_json_file(dest_file);
            nlohmann::json source_metadata;
            {
                boost::nowide::ifstream input(dest_file);
                source_metadata = nlohmann::json::parse(input, nullptr, false);
            }
            m_source_nozzles = read_source_nozzle_inventory(source_metadata);
            ConfigSubstitutionContext strict_substitutions{ForwardCompatibilitySubstitutionRule::Disable};
            const auto machine = source_metadata.find("printer_model");
            const auto technology = source_metadata.find("printer_technology");
            m_legacy_project.reset();
            // Development builds may still write a 7.3 version. This process key
            // was introduced after the automatic no-tower mode was retired.
            m_legacy_flush_schema = !source_metadata.contains("single_color_time_flush_tower");
            if (m_load_model && m_creality_config_info.is_creality && machine != source_metadata.end() &&
                machine->is_string() && *machine != "" && (technology == source_metadata.end() || *technology == "FFF")) {
                // Identify the schema, independent of the build's version string.
                const bool k3 = *machine == "Creality K3" || *machine == "Creality F039";
                normalize_nozzle_type_keys(source_metadata);
                if (!has_nozzle_type_json_parameters(source_metadata))
                    m_legacy_project.emplace().k3 = k3;
            }
            int ret = m_legacy_project ? config.load_from_json(dest_file, config_substitutions, true, key_values, reason,
                legacy_project_reader(config, *m_legacy_project, LegacyProjectSettingSource::Project)) :
                config.load_from_json(dest_file, has_nozzle_type_json_parameters(source_metadata) ?
                    strict_substitutions : config_substitutions, true, key_values, reason);
            if (ret) {
                add_error("Error load config from json:"+reason);
                return false;
            }

            validate_project_filament_constraints(config);
            bool mapping_migrated = false;
            std::string mapping_error;
            const bool type_parameters = has_nozzle_type_parameters(config);
            if (type_parameters) {
                m_migrate_legacy_role_filament_defaults = false;
                validate_nozzle_type_parameter_state(config, physical_filament_count_from_project_config(config));
                mapping_error = validate_project_filament_mapping(config, true);
            }
            if (!type_parameters && is_legacy_creality_project())
                recover_legacy_flush_matrix(config, source_metadata);
            if (!type_parameters && m_legacy_project) {
                if (m_legacy_project->k3)
                    read_legacy_k3_mapping(source_metadata, config, *m_legacy_project);
                else
                    reconcile_legacy_project_overrides(config, physical_filament_count_from_project_config(config), *m_legacy_project);
            }
            if ((type_parameters && !mapping_error.empty()) ||
                (!type_parameters && !prepare_project_filament_mapping_after_load(config, mapping_migrated, mapping_error))) {
                add_error("Invalid project filament nozzle mapping: " + mapping_error);
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": " << mapping_error;
                return false;
            }
            if (mapping_migrated)
                BOOST_LOG_TRIVIAL(info) << "3mf filament nozzle mapping migration: initialized missing mapping fields";

            if (m_migrate_legacy_role_filament_defaults && migrate_legacy_role_filament_defaults(config))
                BOOST_LOG_TRIVIAL(info) << "3mf role filament migration: migrated project config defaults";
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", load project config file successfully from %1%\n") %dest_file;
        }
        return true;
    }

    //BBS: extract project embedded presets
    void _BBS_3MF_Importer::_extract_project_embedded_presets_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, std::vector<Preset*>&project_presets, Model& model, Preset::Type type, bool use_json)
    {
        if (stat.m_uncomp_size > 0) {
            const std::string dest_file = m_backup_path + "/_temp_2.config";
            const bool res = ThreeMFArchive::extract(archive, stat.m_file_index, m_backup_path, "_temp_2.config");
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", extract  %1% from 3mf %2%, ret %3%\n") % dest_file % stat.m_filename % res;
            if (res == 0) {
                add_error("Error while extract auxiliary file to file");
                return;
            }
            //load presets
            DynamicPrintConfig config;
            //ConfigSubstitutions config_substitutions = config.load_from_ini(dest_file, Enable);
            std::map<std::string, std::string> key_values;
            std::string reason;
            nlohmann::json source_metadata;
            if (use_json) {
                boost::nowide::ifstream input(dest_file);
                source_metadata = nlohmann::json::parse(input, nullptr, false);
            }
            if (m_legacy_project && use_json)
                normalize_nozzle_type_keys(source_metadata);
            const bool type_parameters = has_nozzle_type_json_parameters(source_metadata);
            ConfigSubstitutions config_substitutions;
            if (m_legacy_project && !type_parameters) {
                ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Enable};
                if (use_json) {
                    config.load_from_json(dest_file, context, true, key_values, reason,
                        legacy_project_reader(config, *m_legacy_project, LegacyProjectSettingSource::EmbeddedPreset));
                } else {
                    // Early projects stored their detached print preset as INI.
                    boost::nowide::ifstream input(dest_file);
                    boost::property_tree::ptree entries;
                    boost::property_tree::read_ini(input, entries);
                    for (const auto &entry : entries)
                        read_legacy_project_setting(config, entry.first, entry.second.data(), context, *m_legacy_project);
                    PrintConfigDef::handle_legacy_composite(config);
                }
                config_substitutions = std::move(context.substitutions);
            } else {
                config_substitutions = use_json ? config.load_from_json(dest_file,
                    type_parameters ? ForwardCompatibilitySubstitutionRule::Disable : ForwardCompatibilitySubstitutionRule::Enable,
                    key_values, reason) : config.load_from_ini(dest_file, Enable);
            }
            if (!reason.empty()) {
                if (type_parameters || reason.find("Invalid nozzle parameter schema:") != std::string::npos ||
                    reason.find("Invalid filament constraint: ") != std::string::npos)
                    throw ConfigurationError(reason);
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(", load project embedded config from  %1% failed\n") % dest_file;
                //skip this file
                return;
            }
            if (type == Preset::TYPE_FILAMENT)
                validate_filament_constraint_cardinality(config, 1);
            if (type_parameters) {
                const NozzleParameterTable table = type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
                    type == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
                validate_nozzle_type_parameter_table(config, table);
            }
            ConfigOptionString* print_name;
            ConfigOptionStrings* filament_names;
            std::string preset_name;
            if (type == Preset::TYPE_PRINT) {
                print_name = dynamic_cast < ConfigOptionString* > (config.option("print_settings_id"));
                if (!print_name) {
                    if (type_parameters)
                        throw ConfigurationError("Missing project preset identity: print_settings_id");
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(", can not found print_settings_id from  %1%\n") % dest_file;
                    //skip this file
                    return;
                }
                preset_name = print_name->value;
            }
            else if (type == Preset::TYPE_FILAMENT) {
                filament_names = dynamic_cast < ConfigOptionStrings* > (config.option("filament_settings_id"));
                if (!filament_names || filament_names->values.empty()) {
                    if (type_parameters)
                        throw ConfigurationError("Missing project preset identity: filament_settings_id");
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(", can not found filament_settings_id from  %1%\n") % dest_file;
                    //skip this file
                    return;
                }
                preset_name = filament_names->values[0];
            }
            else if (type == Preset::TYPE_PRINTER) {
                print_name = dynamic_cast < ConfigOptionString* > (config.option("printer_settings_id"));
                if (!print_name) {
                    if (type_parameters)
                        throw ConfigurationError("Missing project preset identity: printer_settings_id");
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(", can not found printer_settings_id from  %1%\n") % dest_file;
                    //skip this file
                    return;
                }
                preset_name = print_name->value;
            }
            else {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(", invalid type  %1% from file %2%\n")% Preset::get_type_string(type) % dest_file;
                //skip this file
                return;
            }

            // Earlier type-table projects saved the source name in JSON but
            // left its settings ID empty. Recover only that missing identity.
            if (type_parameters && preset_name.empty()) {
                const auto name = source_metadata.find("name");
                if (name == source_metadata.end() || !name->is_string() || name->get<std::string>().empty())
                    throw ConfigurationError("Missing project preset identity: name");
                preset_name = name->get<std::string>();
                if (type == Preset::TYPE_FILAMENT)
                    filament_names->values = {preset_name};
                else
                    print_name->value = preset_name;
            }

            Preset *preset = new Preset(type, preset_name, false);
            preset->file = dest_file;
            preset->config = std::move(config);
            preset->loaded = true;
            preset->is_project_embedded = true;
            preset->is_external = true;
            preset->is_dirty = false;
            if (type_parameters) {
                preset->alias = source_metadata.value("alias", std::string());
                preset->filament_id = source_metadata.value(BBL_JSON_KEY_FILAMENT_ID, std::string());
            }

            std::string version_str = key_values[BBL_JSON_KEY_VERSION];
            boost::optional<Semver> version = Semver::parse(version_str);
            if (version) {
                preset->version = *version;
            }
            else
                preset->version = this->m_bambuslicer_generator_version?*this->m_bambuslicer_generator_version: Semver();
            /*for (int i = 0; i < config_substitutions.size(); i++)
            {
                //ConfigSubstitution config_substitution;
                //config_substitution.opt_def   = optdef;
                //config_substitution.old_value = value;
                //config_substitution.new_value = ConfigOptionUniquePtr(opt->clone());
                preset->loading_substitutions.emplace_back(std::move(config_substitutions[i]));
            }*/
            if (!config_substitutions.empty()) {
                preset->loading_substitutions = new ConfigSubstitutions();
                *(preset->loading_substitutions) = std::move(config_substitutions);
            }

            project_presets.push_back(preset);
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", create one project embedded preset: %1% from %2%, type %3%\n") % preset_name % dest_file %Preset::get_type_string(type);
        }
    }

    bool _BBS_3MF_Importer::_extract_file_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat,
                                                       const std::string& path, const std::string& directory)
    {
        if (stat.m_uncomp_size == 0 || stat.m_is_directory)
            return true;
        // Dispatch uses the central-directory filename. Its Unicode alias must
        // stay in the same package directory, even if both paths are relative.
        const char *extension = std::strrchr(stat.m_filename, '.');
        if (!boost::algorithm::istarts_with(path, directory) ||
            (directory == METADATA_DIR && (!extension || !boost::algorithm::iends_with(path, extension))) ||
            !ThreeMFArchive::extract(archive, stat.m_file_index, m_backup_path, path)) {
            add_error("Cannot safely extract 3MF file to the project directory");
            return false;
        }
        return true;
    }

    void _BBS_3MF_Importer::_extract_layer_heights_profile_config_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)
    {
        if (stat.m_uncomp_size > 0) {
            std::string buffer((size_t)stat.m_uncomp_size, 0);
            mz_bool res = mz_zip_reader_extract_to_mem(&archive, stat.m_file_index, (void*)buffer.data(), (size_t)stat.m_uncomp_size, 0);
            if (res == 0) {
                add_error("Error while reading layer heights profile data to buffer");
                return;
            }

            if (buffer.back() == '\n')
                buffer.pop_back();

            std::vector<std::string> objects;
            boost::split(objects, buffer, boost::is_any_of("\n"), boost::token_compress_off);

            for (const std::string& object : objects)             {
                std::vector<std::string> object_data;
                boost::split(object_data, object, boost::is_any_of("|"), boost::token_compress_off);
                if (object_data.size() != 2) {
                    add_error("Error while reading object data");
                    continue;
                }

                std::vector<std::string> object_data_id;
                boost::split(object_data_id, object_data[0], boost::is_any_of("="), boost::token_compress_off);
                if (object_data_id.size() != 2) {
                    add_error("Error while reading object id");
                    continue;
                }

                int object_id = std::atoi(object_data_id[1].c_str());
                if (object_id == 0) {
                    add_error("Found invalid object id");
                    continue;
                }

                IdToLayerHeightsProfileMap::iterator object_item = m_layer_heights_profiles.find(object_id);
                if (object_item != m_layer_heights_profiles.end()) {
                    add_error("Found duplicated layer heights profile");
                    continue;
                }

                std::vector<std::string> object_data_profile;
                boost::split(object_data_profile, object_data[1], boost::is_any_of(";"), boost::token_compress_off);
                if (object_data_profile.size() <= 4 || object_data_profile.size() % 2 != 0) {
                    add_error("Found invalid layer heights profile");
                    continue;
                }

                std::vector<coordf_t> profile;
                profile.reserve(object_data_profile.size());

                for (const std::string& value : object_data_profile) {
                    profile.push_back((coordf_t)std::atof(value.c_str()));
                }

                m_layer_heights_profiles.insert({ object_id, profile });
            }
        }
    }
    
    void _BBS_3MF_Importer::_extract_layer_config_ranges_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat, ConfigSubstitutionContext& config_substitutions)
    {
        if (stat.m_uncomp_size > 0) {
            std::string buffer((size_t)stat.m_uncomp_size, 0);
            mz_bool res = mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, (void*)buffer.data(), (size_t)stat.m_uncomp_size, 0);
            if (res == 0) {
                add_error("Error while reading layer config ranges data to buffer");
                return;
            }

            std::istringstream iss(buffer); // wrap returned xml to istringstream
            pt::ptree objects_tree;
            pt::read_xml(iss, objects_tree);

            for (const auto& object : objects_tree.get_child("objects")) {
                pt::ptree object_tree = object.second;
                int obj_idx = object_tree.get<int>("<xmlattr>.id", -1);
                if (obj_idx <= 0) {
                    add_error("Found invalid object id");
                    continue;
                }

                IdToLayerConfigRangesMap::iterator object_item = m_layer_config_ranges.find(obj_idx);
                if (object_item != m_layer_config_ranges.end()) {
                    add_error("Found duplicated layer config range");
                    continue;
                }

                t_layer_config_ranges config_ranges;

                for (const auto& range : object_tree) {
                    if (range.first != "range")
                        continue;
                    pt::ptree range_tree = range.second;
                    double min_z = range_tree.get<double>("<xmlattr>.min_z");
                    double max_z = range_tree.get<double>("<xmlattr>.max_z");

                    // get Z range information
                    DynamicPrintConfig config;

                    for (const auto& option : range_tree) {
                        if (option.first != "option")
                            continue;
                        std::string opt_key = option.second.get<std::string>("<xmlattr>.opt_key");
                        std::string value = option.second.data();

                        load_local_parameter(config, opt_key, value, config_substitutions, m_legacy_project);
                    }

                    config_ranges[{ min_z, max_z }].assign_config(std::move(config));
                }

                if (!config_ranges.empty())
                    m_layer_config_ranges.insert({ obj_idx, std::move(config_ranges) });
            }
        }
    }

    void _BBS_3MF_Importer::_extract_brim_ear_points_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)
    {
        if (stat.m_uncomp_size == 0)
            return;

        std::string buffer((size_t) stat.m_uncomp_size, 0);
        mz_bool res = mz_zip_reader_extract_to_mem(&archive, stat.m_file_index, (void*) buffer.data(), (size_t) stat.m_uncomp_size, 0);
        if (res == 0) {
            add_error("Error while reading brim ear points data to buffer");
            return;
        }

        if (buffer.back() == '\n')
            buffer.pop_back();

        std::vector<std::string> objects;
        boost::split(objects, buffer, boost::is_any_of("\n"), boost::token_compress_off);

        int version = 0;
        const std::string key("brim_points_format_version=");
        if (!objects.empty() && boost::algorithm::starts_with(objects.front(), key)) {
            version = std::atoi(objects.front().c_str() + key.size());
            objects.erase(objects.begin());
        }

        const size_t values_per_point = version == 0 ? 4 : version == 1 ? 5 : 0;
        if (values_per_point == 0) {
            add_error("Unsupported brim ear points format version");
            return;
        }

        for (const std::string& object : objects) {
            std::vector<std::string> object_data;
            boost::split(object_data, object, boost::is_any_of("|"), boost::token_compress_off);
            if (object_data.size() != 2) {
                add_error("Error while reading brim ear object data");
                continue;
            }

            std::vector<std::string> object_data_id;
            boost::split(object_data_id, object_data[0], boost::is_any_of("="), boost::token_compress_off);
            if (object_data_id.size() != 2) {
                add_error("Error while reading brim ear object id");
                continue;
            }

            const int object_id = std::atoi(object_data_id[1].c_str());
            if (object_id <= 0) {
                add_error("Found invalid brim ear object id");
                continue;
            }

            if (m_brim_ear_points.find(object_id) != m_brim_ear_points.end()) {
                add_error("Found duplicated brim ear points");
                continue;
            }

            std::vector<std::string> object_data_points;
            boost::split(object_data_points, object_data[1], boost::is_any_of(" "), boost::token_compress_on);
            if (object_data_points.size() % values_per_point != 0) {
                add_error("Invalid brim ear points data");
                continue;
            }

            BrimPoints brim_ear_points;
            brim_ear_points.reserve(object_data_points.size() / values_per_point);
            for (size_t i = 0; i < object_data_points.size(); i += values_per_point) {
                brim_ear_points.emplace_back(float(std::atof(object_data_points[i].c_str())),
                                             float(std::atof(object_data_points[i + 1].c_str())),
                                             float(std::atof(object_data_points[i + 2].c_str())),
                                             float(std::atof(object_data_points[i + 3].c_str())));
            }

            if (!brim_ear_points.empty())
                m_brim_ear_points.emplace(object_id, std::move(brim_ear_points));
        }
    }

    /*
    void _BBS_3MF_Importer::_extract_sla_support_points_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)
    {
        if (stat.m_uncomp_size > 0) {
            std::string buffer((size_t)stat.m_uncomp_size, 0);
            mz_bool res = mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, (void*)buffer.data(), (size_t)stat.m_uncomp_size, 0);
            if (res == 0) {
                add_error("Error while reading sla support points data to buffer");
                return;
            }

            if (buffer.back() == '\n')
                buffer.pop_back();

            std::vector<std::string> objects;
            boost::split(objects, buffer, boost::is_any_of("\n"), boost::token_compress_off);

            // Info on format versioning - see 3mf.hpp
            int version = 0;
            std::string key("support_points_format_version=");
            if (!objects.empty() && objects[0].find(key) != std::string::npos) {
                objects[0].erase(objects[0].begin(), objects[0].begin() + long(key.size())); // removes the string
                version = std::stoi(objects[0]);
                objects.erase(objects.begin()); // pop the header
            }

            for (const std::string& object : objects) {
                std::vector<std::string> object_data;
                boost::split(object_data, object, boost::is_any_of("|"), boost::token_compress_off);

                if (object_data.size() != 2) {
                    add_error("Error while reading object data");
                    continue;
                }

                std::vector<std::string> object_data_id;
                boost::split(object_data_id, object_data[0], boost::is_any_of("="), boost::token_compress_off);
                if (object_data_id.size() != 2) {
                    add_error("Error while reading object id");
                    continue;
                }

                int object_id = std::atoi(object_data_id[1].c_str());
                if (object_id == 0) {
                    add_error("Found invalid object id");
                    continue;
                }

                IdToSlaSupportPointsMap::iterator object_item = m_sla_support_points.find(object_id);
                if (object_item != m_sla_support_points.end()) {
                    add_error("Found duplicated SLA support points");
                    continue;
                }

                std::vector<std::string> object_data_points;
                boost::split(object_data_points, object_data[1], boost::is_any_of(" "), boost::token_compress_off);

                std::vector<sla::SupportPoint> sla_support_points;

                if (version == 0) {
                    for (unsigned int i=0; i<object_data_points.size(); i+=3)
                    sla_support_points.emplace_back(float(std::atof(object_data_points[i+0].c_str())),
                                                    float(std::atof(object_data_points[i+1].c_str())),
													float(std::atof(object_data_points[i+2].c_str())),
                                                    0.4f,
                                                    false);
                }
                if (version == 1) {
                    for (unsigned int i=0; i<object_data_points.size(); i+=5)
                    sla_support_points.emplace_back(float(std::atof(object_data_points[i+0].c_str())),
                                                    float(std::atof(object_data_points[i+1].c_str())),
                                                    float(std::atof(object_data_points[i+2].c_str())),
                                                    float(std::atof(object_data_points[i+3].c_str())),
													//FIXME storing boolean as 0 / 1 and importing it as float.
                                                    std::abs(std::atof(object_data_points[i+4].c_str()) - 1.) < EPSILON);
                }

                if (!sla_support_points.empty())
                    m_sla_support_points.insert({ object_id, sla_support_points });
            }
        }
    }

    void _BBS_3MF_Importer::_extract_sla_drain_holes_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)
    {
        if (stat.m_uncomp_size > 0) {
            std::string buffer(size_t(stat.m_uncomp_size), 0);
            mz_bool res = mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, (void*)buffer.data(), (size_t)stat.m_uncomp_size, 0);
            if (res == 0) {
                add_error("Error while reading sla support points data to buffer");
                return;
            }

            if (buffer.back() == '\n')
                buffer.pop_back();

            std::vector<std::string> objects;
            boost::split(objects, buffer, boost::is_any_of("\n"), boost::token_compress_off);

            // Info on format versioning - see 3mf.hpp
            int version = 0;
            std::string key("drain_holes_format_version=");
            if (!objects.empty() && objects[0].find(key) != std::string::npos) {
                objects[0].erase(objects[0].begin(), objects[0].begin() + long(key.size())); // removes the string
                version = std::stoi(objects[0]);
                objects.erase(objects.begin()); // pop the header
            }

            for (const std::string& object : objects) {
                std::vector<std::string> object_data;
                boost::split(object_data, object, boost::is_any_of("|"), boost::token_compress_off);

                if (object_data.size() != 2) {
                    add_error("Error while reading object data");
                    continue;
                }

                std::vector<std::string> object_data_id;
                boost::split(object_data_id, object_data[0], boost::is_any_of("="), boost::token_compress_off);
                if (object_data_id.size() != 2) {
                    add_error("Error while reading object id");
                    continue;
                }

                int object_id = std::atoi(object_data_id[1].c_str());
                if (object_id == 0) {
                    add_error("Found invalid object id");
                    continue;
                }

                IdToSlaDrainHolesMap::iterator object_item = m_sla_drain_holes.find(object_id);
                if (object_item != m_sla_drain_holes.end()) {
                    add_error("Found duplicated SLA drain holes");
                    continue;
                }

                std::vector<std::string> object_data_points;
                boost::split(object_data_points, object_data[1], boost::is_any_of(" "), boost::token_compress_off);

                sla::DrainHoles sla_drain_holes;

                if (version == 1) {
                    for (unsigned int i=0; i<object_data_points.size(); i+=8)
                        sla_drain_holes.emplace_back(Vec3f{float(std::atof(object_data_points[i+0].c_str())),
                                                      float(std::atof(object_data_points[i+1].c_str())),
                                                      float(std::atof(object_data_points[i+2].c_str()))},
                                                     Vec3f{float(std::atof(object_data_points[i+3].c_str())),
                                                      float(std::atof(object_data_points[i+4].c_str())),
                                                      float(std::atof(object_data_points[i+5].c_str()))},
                                                      float(std::atof(object_data_points[i+6].c_str())),
                                                      float(std::atof(object_data_points[i+7].c_str())));
                }

                // The holes are saved elevated above the mesh and deeper (bad idea indeed).
                // This is retained for compatibility.
                // Place the hole to the mesh and make it shallower to compensate.
                // The offset is 1 mm above the mesh.
                for (sla::DrainHole& hole : sla_drain_holes) {
                    hole.pos += hole.normal.normalized();
                    hole.height -= 1.f;
                }

                if (!sla_drain_holes.empty())
                    m_sla_drain_holes.insert({ object_id, sla_drain_holes });
            }
        }
    }*/

    void _BBS_3MF_Importer::_extract_embossed_svg_shape_file(const std::string &filename, mz_zip_archive &archive, const mz_zip_archive_file_stat &stat){
        assert(m_path_to_emboss_shape_files.find(filename) == m_path_to_emboss_shape_files.end());
        auto file = std::make_unique<std::string>(stat.m_uncomp_size, '\0');
        mz_bool res  = mz_zip_reader_extract_to_mem(&archive, stat.m_file_index, (void *) file->data(), stat.m_uncomp_size, 0);
        if (res == 0) {
            add_error("Error while reading svg shape for emboss");
            return;
        }
        
        // store for case svg is loaded before volume
        m_path_to_emboss_shape_files[filename] = std::move(file);
        
        // find embossed volume, for case svg is loaded after volume
        for (const ModelObject* object : m_model->objects)
        for (ModelVolume *volume : object->volumes) {
            std::optional<EmbossShape> &es = volume->emboss_shape;
            if (!es.has_value())
                continue;
            std::optional<EmbossShape::SvgFile> &svg = es->svg_file;
            if (!svg.has_value())
                continue;
            if (filename.compare(svg->path_in_3mf) == 0)
                svg->file_data = m_path_to_emboss_shape_files[filename];
        }
    }

    void _BBS_3MF_Importer::_extract_assembly_tree_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)
    {
        if (stat.m_uncomp_size == 0)
            return;
        if (stat.m_uncomp_size > ASSEMBLY_JSON_MAX_UNCOMPRESSED_SIZE) {
            add_error("assembly_tree.json exceeds the 64 MiB safety limit");
            return;
        }
        std::string buffer(size_t(stat.m_uncomp_size), '\0');
        if (!mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, buffer.data(), size_t(stat.m_uncomp_size), 0)) {
            add_error("Error while reading assembly_tree.json from archive");
            return;
        }
        m_model->set_assembly_tree_json_str(std::move(buffer));
    }

    void _BBS_3MF_Importer::_extract_assembly_steps_json_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)
    {
        if (stat.m_uncomp_size == 0)
            return;
        if (stat.m_uncomp_size > ASSEMBLY_JSON_MAX_UNCOMPRESSED_SIZE) {
            add_error("assembly_step.json exceeds the 64 MiB safety limit");
            return;
        }
        std::string buffer(size_t(stat.m_uncomp_size), '\0');
        if (!mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, buffer.data(), size_t(stat.m_uncomp_size), 0)) {
            add_error("Error while reading assembly_step.json from archive");
            return;
        }
        // Keep raw JSON until the object/volume graph and its final names are complete.
        m_model->set_assembly_steps_json_str(std::move(buffer));
    }

    void _BBS_3MF_Importer::_extract_assembly_model_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)
    {
        if (stat.m_uncomp_size == 0)
            return;
        if (stat.m_uncomp_size > ASSEMBLY_JSON_MAX_UNCOMPRESSED_SIZE) {
            add_error("assembly_model.json exceeds the 64 MiB safety limit");
            return;
        }
        std::string buffer(size_t(stat.m_uncomp_size), '\0');
        if (!mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, buffer.data(), size_t(stat.m_uncomp_size), 0)) {
            add_error("Error while reading assembly_model.json from archive");
            return;
        }
        // The independent model is rebuilt lazily and rebinds meshes through the prepare model's part_guid.
        m_model->set_assembly_model_json_str(std::move(buffer));
    }

    void _BBS_3MF_Importer::_extract_custom_gcode_per_print_z_from_archive(::mz_zip_archive &archive, const mz_zip_archive_file_stat &stat)
    {
        //BBS: add plate tree related logic
        if (stat.m_uncomp_size > 0) {
            std::string buffer((size_t)stat.m_uncomp_size, 0);
            mz_bool res = mz_zip_reader_extract_file_to_mem(&archive, stat.m_filename, (void*)buffer.data(), (size_t)stat.m_uncomp_size, 0);
            if (res == 0) {
                add_error("Error while reading custom Gcodes per height data to buffer");
                return;
            }

            std::istringstream iss(buffer); // wrap returned xml to istringstream
            pt::ptree main_tree;
            pt::read_xml(iss, main_tree);

            if (main_tree.front().first != "custom_gcodes_per_layer")
                return;

            auto extract_code = [this](int plate_id, pt::ptree code_tree) {
                for (const auto& code : code_tree) {
                    if (code.first == "mode") {
                        pt::ptree tree = code.second;
                        std::string mode = tree.get<std::string>("<xmlattr>.value");
                        m_model->plates_custom_gcodes[plate_id - 1].mode = mode == CustomGCode::SingleExtruderMode ? CustomGCode::Mode::SingleExtruder :
                            mode == CustomGCode::MultiAsSingleMode ? CustomGCode::Mode::MultiAsSingle :
                            CustomGCode::Mode::MultiExtruder;
                    }
                    if (code.first == "layer") {
                        pt::ptree tree = code.second;
                        double print_z = tree.get<double>("<xmlattr>.top_z");
                        int extruder = tree.get<int>("<xmlattr>.extruder");
                        std::string color = tree.get<std::string>("<xmlattr>.color");

                        CustomGCode::Type   type;
                        std::string         extra;
                        pt::ptree attr_tree = tree.find("<xmlattr>")->second;
                        if (attr_tree.find("type") == attr_tree.not_found()) {
                            // It means that data was saved in old version (2.2.0 and older) of PrusaSlicer
                            // read old data ...
                            std::string gcode = tree.get<std::string>("<xmlattr>.gcode");
                            // ... and interpret them to the new data
                            type = gcode == "M600" ? CustomGCode::ColorChange :
                                gcode == "M601" ? CustomGCode::PausePrint :
                                gcode == "tool_change" ? CustomGCode::ToolChange : CustomGCode::Custom;
                            extra = type == CustomGCode::PausePrint ? color :
                                type == CustomGCode::Custom ? gcode : "";
                        }
                        else {
                            type = static_cast<CustomGCode::Type>(tree.get<int>("<xmlattr>.type"));
                            extra = tree.get<std::string>("<xmlattr>.extra");
                        }
                        m_model->plates_custom_gcodes[plate_id - 1].gcodes.push_back(CustomGCode::Item{ print_z, type, extruder, color, extra });
                    }
                }
            };

            m_model->plates_custom_gcodes.clear();

            bool has_plate_info = false;
            for (const auto& element : main_tree.front().second) {
                if (element.first == "plate") {
                    has_plate_info = true;

                    int plate_id = -1;
                    pt::ptree code_tree = element.second;
                    for (const auto& code : code_tree) {
                        if (code.first == "plate_info") {
                            plate_id = code.second.get<int>("<xmlattr>.id");
                        }

                    }
                    if (plate_id == -1)
                        continue;

                    extract_code(plate_id, code_tree);
                }
            }

            if (!has_plate_info) {
                int plate_id = 1;
                pt::ptree code_tree = main_tree.front().second;
                extract_code(plate_id, code_tree);
            }
        }
    }

    void _BBS_3MF_Importer::_handle_start_model_xml_element(const char* name, const char** attributes)
    {
        if (m_xml_parser == nullptr)
            return;

        bool res = true;
        unsigned int num_attributes = (unsigned int)XML_GetSpecifiedAttributeCount(m_xml_parser);
        if (::strcmp(MODEL_TAG, name) == 0)
            m_material_prefixes = material_prefixes(attributes, num_attributes);

        if (::strcmp(MODEL_TAG, name) == 0)
            res = _handle_start_model(attributes, num_attributes);
        else if (::strcmp(RESOURCES_TAG, name) == 0)
            res = _handle_start_resources(attributes, num_attributes);
        else if (::strcmp(OBJECT_TAG, name) == 0)
            res = _handle_start_object(attributes, num_attributes);
        else if (is_material_element(name, m_material_prefixes, "colorgroup"))
            res = _handle_start_color_group(attributes, num_attributes);
        else if (is_material_element(name, m_material_prefixes, "color"))
            res = _handle_start_color(attributes, num_attributes);
        else if (::strcmp(TEXTURE_2D_TAG, name) == 0)
            res = _handle_start_texture_2d(attributes, num_attributes);
        else if (::strcmp(TEXTURE_2D_GROUP_TAG, name) == 0)
            res = _handle_start_texture_2d_group(attributes, num_attributes);
        else if (::strcmp(TEX2COORD_TAG, name) == 0)
            res = _handle_start_tex2coord(attributes, num_attributes);
        else if (::strcmp(MESH_TAG, name) == 0)
            res = _handle_start_mesh(attributes, num_attributes);
        else if (::strcmp(VERTICES_TAG, name) == 0)
            res = _handle_start_vertices(attributes, num_attributes);
        else if (::strcmp(VERTEX_TAG, name) == 0)
            res = _handle_start_vertex(attributes, num_attributes);
        else if (::strcmp(TRIANGLES_TAG, name) == 0)
            res = _handle_start_triangles(attributes, num_attributes);
        else if (::strcmp(TRIANGLE_TAG, name) == 0)
            res = _handle_start_triangle(attributes, num_attributes);
        else if (::strcmp(COMPONENTS_TAG, name) == 0)
            res = _handle_start_components(attributes, num_attributes);
        else if (::strcmp(COMPONENT_TAG, name) == 0)
            res = _handle_start_component(attributes, num_attributes);
        else if (::strcmp(BUILD_TAG, name) == 0)
            res = _handle_start_build(attributes, num_attributes);
        else if (::strcmp(ITEM_TAG, name) == 0)
            res = _handle_start_item(attributes, num_attributes);
        else if (::strcmp(METADATA_TAG, name) == 0)
            res = _handle_start_metadata(attributes, num_attributes);

        if (!res)
            _stop_xml_parser();
    }

    void _BBS_3MF_Importer::_handle_end_model_xml_element(const char* name)
    {
        if (m_xml_parser == nullptr)
            return;

        bool res = true;

        if (::strcmp(MODEL_TAG, name) == 0)
            res = _handle_end_model();
        else if (::strcmp(RESOURCES_TAG, name) == 0)
            res = _handle_end_resources();
        else if (::strcmp(OBJECT_TAG, name) == 0)
            res = _handle_end_object();
        else if (is_material_element(name, m_material_prefixes, "colorgroup"))
            res = _handle_end_color_group();
        else if (is_material_element(name, m_material_prefixes, "color"))
            res = _handle_end_color();
        else if (::strcmp(TEXTURE_2D_TAG, name) == 0)
            res = _handle_end_texture_2d();
        else if (::strcmp(TEXTURE_2D_GROUP_TAG, name) == 0)
            res = _handle_end_texture_2d_group();
        else if (::strcmp(TEX2COORD_TAG, name) == 0)
            res = _handle_end_tex2coord();
        else if (::strcmp(MESH_TAG, name) == 0)
            res = _handle_end_mesh();
        else if (::strcmp(VERTICES_TAG, name) == 0)
            res = _handle_end_vertices();
        else if (::strcmp(VERTEX_TAG, name) == 0)
            res = _handle_end_vertex();
        else if (::strcmp(TRIANGLES_TAG, name) == 0)
            res = _handle_end_triangles();
        else if (::strcmp(TRIANGLE_TAG, name) == 0)
            res = _handle_end_triangle();
        else if (::strcmp(COMPONENTS_TAG, name) == 0)
            res = _handle_end_components();
        else if (::strcmp(COMPONENT_TAG, name) == 0)
            res = _handle_end_component();
        else if (::strcmp(BUILD_TAG, name) == 0)
            res = _handle_end_build();
        else if (::strcmp(ITEM_TAG, name) == 0)
            res = _handle_end_item();
        else if (::strcmp(METADATA_TAG, name) == 0)
            res = _handle_end_metadata();

        if (!res)
            _stop_xml_parser();
    }

    void _BBS_3MF_Importer::_handle_xml_characters(const XML_Char* s, int len)
    {
        m_curr_characters.append(s, len);
    }

    void _BBS_3MF_Importer::_handle_start_config_xml_element(const char* name, const char** attributes)
    {
        if (m_xml_parser == nullptr)
            return;

        bool res = true;
        unsigned int num_attributes = (unsigned int)XML_GetSpecifiedAttributeCount(m_xml_parser);

        if (::strcmp(CONFIG_TAG, name) == 0)
            res = _handle_start_config(attributes, num_attributes);
        else if (::strcmp(OBJECT_TAG, name) == 0)
            res = _handle_start_config_object(attributes, num_attributes);
        else if (::strcmp(VOLUME_TAG, name) == 0)
            res = _handle_start_config_volume(attributes, num_attributes);
        else if (::strcmp(PART_TAG, name) == 0)
            res = _handle_start_config_volume(attributes, num_attributes);
        else if (::strcmp(MESH_STAT_TAG, name) == 0)
            res = _handle_start_config_volume_mesh(attributes, num_attributes);
        else if (::strcmp(METADATA_TAG, name) == 0)
            res = _handle_start_config_metadata(attributes, num_attributes);
        else if (::strcmp(SHAPE_TAG, name) == 0)
            res = _handle_start_shape_configuration(attributes, num_attributes);
        else if (::strcmp(TEXT_TAG, name) == 0)
            res = _handle_start_text_configuration(attributes, num_attributes);
        else if (::strcmp(PLATE_TAG, name) == 0)
            res = _handle_start_config_plater(attributes, num_attributes);
        else if (::strcmp(INSTANCE_TAG, name) == 0)
            res = _handle_start_config_plater_instance(attributes, num_attributes);
        else if (::strcmp(FILAMENT_TAG, name) == 0)
            res = _handle_start_config_filament(attributes, num_attributes);
        else if (::strcmp(SLICE_WARNING_TAG, name) == 0)
            res = _handle_start_config_warning(attributes, num_attributes);
        else if (::strcmp(ASSEMBLE_TAG, name) == 0)
            res = _handle_start_assemble(attributes, num_attributes);
        else if (::strcmp(ASSEMBLE_ITEM_TAG, name) == 0)
            res = _handle_start_assemble_item(attributes, num_attributes);
        else if (::strcmp(TEXT_INFO_TAG, name) == 0)
            res = _handle_start_text_info_item(attributes, num_attributes);

        if (!res)
            _stop_xml_parser();
    }

    void _BBS_3MF_Importer::_handle_end_config_xml_element(const char* name)
    {
        if (m_xml_parser == nullptr)
            return;

        bool res = true;

        if (::strcmp(CONFIG_TAG, name) == 0)
            res = _handle_end_config();
        else if (::strcmp(OBJECT_TAG, name) == 0)
            res = _handle_end_config_object();
        else if (::strcmp(VOLUME_TAG, name) == 0)
            res = _handle_end_config_volume();
        else if (::strcmp(PART_TAG, name) == 0)
            res = _handle_end_config_volume();
        else if (::strcmp(MESH_STAT_TAG, name) == 0)
            res = _handle_end_config_volume_mesh();
        else if (::strcmp(METADATA_TAG, name) == 0)
            res = _handle_end_config_metadata();
        else if (::strcmp(PLATE_TAG, name) == 0)
            res = _handle_end_config_plater();
        else if (::strcmp(FILAMENT_TAG, name) == 0)
            res = _handle_end_config_filament();
        else if (::strcmp(INSTANCE_TAG, name) == 0)
            res = _handle_end_config_plater_instance();
        else if (::strcmp(ASSEMBLE_TAG, name) == 0)
            res = _handle_end_assemble();
        else if (::strcmp(ASSEMBLE_ITEM_TAG, name) == 0)
            res = _handle_end_assemble_item();

        if (!res)
            _stop_xml_parser();
    }

    bool _BBS_3MF_Importer::_handle_start_model(const char** attributes, unsigned int num_attributes)
    {
        m_unit_factor = bbs_get_unit_factor(bbs_get_attribute_value_string(attributes, num_attributes, UNIT_ATTR));

        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_model()
    {
        // BBS: Production Extension
        if (!m_sub_model_path.empty())
            return true;

        // deletes all non-built or non-instanced objects
        for (const IdToModelObjectMap::value_type& object : m_objects) {
            if (object.second >= int(m_model->objects.size())) {
                add_error("Unable to find object");
                return false;
            }
            ModelObject *model_object = m_model->objects[object.second];
            if (model_object != nullptr && model_object->instances.size() == 0)
                m_model->delete_object(model_object);
        }

        //construct the index maps
        for (const IdToCurrentObjectMap::value_type& object : m_current_objects) {
            m_index_paths.insert({ object.first.second, object.first.first});
        }

        if (!m_is_bbl_3mf) {
            // if the 3mf was not produced by CrealityPrint and there is only one object,
            // set the object name to match the filename
            if (m_model->objects.size() == 1)
                m_model->objects.front()->name = m_name;
        }

        // applies instances' matrices
        for (Instance& instance : m_instances) {
            if (instance.instance != nullptr && instance.instance->get_object() != nullptr)
                // apply the transform to the instance
                _apply_transform(*instance.instance, instance.transform);
        }

        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_resources(const char** attributes, unsigned int num_attributes)
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_resources()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_object(const char** attributes, unsigned int num_attributes)
    {
        // reset current object data
        if (m_curr_object) {
            delete m_curr_object;
            m_curr_object = nullptr;
        }

        std::string object_type = bbs_get_attribute_value_string(attributes, num_attributes, TYPE_ATTR);

        if (bbs_is_valid_object_type(object_type)) {
            if (!m_curr_object) {
                m_curr_object = new CurrentObject();
                // create new object (it may be removed later if no instances are generated from it)
                /*m_curr_object->model_object_idx = (int)m_model->objects.size();
                m_curr_object.object = m_model->add_object();
                if (m_curr_object.object == nullptr) {
                    add_error("Unable to create object");
                    return false;
                }*/
            }

            m_curr_object->id = bbs_get_attribute_value_int(attributes, num_attributes, ID_ATTR);
            m_curr_object->name = bbs_get_attribute_value_string(attributes, num_attributes, NAME_ATTR);

            m_curr_object->uuid = bbs_get_attribute_value_string(attributes, num_attributes, PUUID_ATTR);
            if (m_curr_object->uuid.empty()) {
                m_curr_object->uuid = bbs_get_attribute_value_string(attributes, num_attributes, PUUID_LOWER_ATTR);
            }
            m_curr_object->pid = bbs_get_attribute_value_charptr(attributes, num_attributes, PID_ATTR) != nullptr
                ? bbs_get_attribute_value_int(attributes, num_attributes, PID_ATTR) : -1;
            m_curr_object->pindex = bbs_get_attribute_value_charptr(attributes, num_attributes, PINDEX_ATTR) != nullptr
                ? bbs_get_attribute_value_int(attributes, num_attributes, PINDEX_ATTR) : 0;
        }

        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_object()
    {
        if (!m_load_model) {
            delete m_curr_object;
            m_curr_object = nullptr;
            return true;
        }
        if (!m_curr_object || (m_curr_object->id == -1)) {
            add_error("Found invalid object");
            return false;
        }
        else {
            if (m_is_bbl_3mf && boost::ends_with(m_curr_object->uuid, OBJECT_UUID_SUFFIX) && m_load_restore) {
                // Adjust backup object/volume id
                std::istringstream iss(m_curr_object->uuid);
                int backup_id;
                bool need_replace = false;
                if (iss >> std::hex >> backup_id) {
                    need_replace = (m_curr_object->id != backup_id);
                    m_curr_object->id = backup_id;
                }
                if (!m_curr_object->components.empty())
                {
                    Id first_id = m_curr_object->components.front().object_id;
                    first_id.second = 0;
                    IdToCurrentObjectMap::iterator current_object = m_current_objects.lower_bound(first_id);
                    IdToCurrentObjectMap new_map;
                    for (int index = 0; index < m_curr_object->components.size(); index++)
                    {
                        Component& component = m_curr_object->components[index];
                        Id new_id = component.object_id;
                        new_id.second = (index + 1) << 16 | backup_id;
                        if (current_object != m_current_objects.end()
                                && (new_id.first.empty() || new_id.first == current_object->first.first)) {
                            current_object->second.id   = new_id.second;
                            new_map.insert({new_id, std::move(current_object->second)});
                            current_object = m_current_objects.erase(current_object);
                        }
                        else {
                            add_error("can not find object for component, id=" + std::to_string(component.object_id.second));
                            delete m_curr_object;
                            m_curr_object = nullptr;
                            return false;
                        }
                        component.object_id.second = new_id.second;
                    }
                    for (auto & obj : new_map)
                        m_current_objects.insert({obj.first, std::move(obj.second)});
                }
            }

            Id id = std::make_pair(m_sub_model_path, m_curr_object->id);
            if (m_current_objects.find(id) == m_current_objects.end()) {
                m_current_objects.insert({ id, std::move(*m_curr_object) });
                delete m_curr_object;
                m_curr_object = nullptr;
            }
            else {
                add_error("Found object with duplicate id");
                delete m_curr_object;
                m_curr_object = nullptr;
                return false;
            }
        }

        /*if (m_curr_object.object != nullptr) {
            if (m_curr_object.id != -1) {
                if (m_curr_object.geometry.empty()) {
                    // no geometry defined
                    // remove the object from the model
                    m_model->delete_object(m_curr_object.object);

                    if (m_curr_object.components.empty()) {
                        // no components defined -> invalid object, delete it
                        IdToModelObjectMap::iterator object_item = m_objects.find(id);
                        if (object_item != m_objects.end())
                            m_objects.erase(object_item);

                        IdToAliasesMap::iterator alias_item = m_objects_aliases.find(id);
                        if (alias_item != m_objects_aliases.end())
                            m_objects_aliases.erase(alias_item);
                    }
                    else
                        // adds components to aliases
                        m_objects_aliases.insert({ id, m_curr_object.components });
                }
                else {
                    // geometry defined, store it for later use
                    m_geometries.insert({ id, std::move(m_curr_object.geometry) });

                    // stores the object for later use
                    if (m_objects.find(id) == m_objects.end()) {
                        m_objects.insert({ id, m_curr_object.model_object_idx });
                        m_objects_aliases.insert({ id, { 1, Component(m_curr_object.id) } }); // aliases itself
                    }
                    else {
                        add_error("Found object with duplicate id");
                        return false;
                    }
                }
            }
            else {
                //sub objects
            }
        }*/

        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_color_group(const char **attributes, unsigned int num_attributes)
    {
        m_current_color_group = bbs_get_attribute_value_int(attributes, num_attributes, ID_ATTR);
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_color_group()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_color(const char **attributes, unsigned int num_attributes)
    {
        std::string color = bbs_get_attribute_value_string(attributes, num_attributes, COLOR_ATTR);
        m_group_id_to_color[m_current_color_group].push_back(color);
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_color()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_texture_2d(const char **attributes, unsigned int num_attributes)
    {
        int id = -1;
        if (!parse_3mf_int_attribute(attributes, num_attributes, ID_ATTR, id) || id <= 0)
            return true;

        ThreeMfTexture2DResource resource;
        resource.content_type = bbs_get_attribute_value_string(attributes, num_attributes, CONTENTTYPE_ATTR);
        resource.sampling.address_u = SurfaceTextureAddressMode::Repeat;
        resource.sampling.address_v = SurfaceTextureAddressMode::Repeat;
        resource.sampling.filter = SurfaceTextureFilterMode::Bilinear;
        resource.sampling.uv_origin = SurfaceUvOrigin::BottomLeft;

        const std::string raw_path = xml_unescape(bbs_get_attribute_value_string(attributes, num_attributes, PATH_ATTR));
        const bool path_valid = safe_3mf_texture_part_path(raw_path, resource.path);
        const bool content_valid = resource.content_type.empty() ?
            boost::algorithm::iends_with(resource.path, ".png") :
            boost::algorithm::iequals(resource.content_type, "image/png");
        resource.valid = path_valid && content_valid &&
            parse_3mf_texture_address_mode(bbs_get_attribute_value_string(attributes, num_attributes, TILESTYLEU_ATTR), resource.sampling.address_u) &&
            parse_3mf_texture_address_mode(bbs_get_attribute_value_string(attributes, num_attributes, TILESTYLEV_ATTR), resource.sampling.address_v) &&
            parse_3mf_texture_filter_mode(bbs_get_attribute_value_string(attributes, num_attributes, FILTER_ATTR), resource.sampling.filter);

        const auto inserted = m_texture_resources.emplace(id, std::move(resource));
        if (!inserted.second)
            inserted.first->second.valid = false;
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_texture_2d()
    {
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_texture_2d_group(const char **attributes, unsigned int num_attributes)
    {
        int id = -1;
        int tex_id = -1;
        if (!parse_3mf_int_attribute(attributes, num_attributes, ID_ATTR, id) || id <= 0 ||
            !parse_3mf_int_attribute(attributes, num_attributes, TEXID_ATTR, tex_id) || tex_id <= 0) {
            m_current_texture_group = -1;
            return true;
        }

        ThreeMfTexture2DGroupResource group;
        group.tex_id = tex_id;
        const auto inserted = m_texture_groups.emplace(id, std::move(group));
        m_current_texture_group = id;
        if (!inserted.second)
            inserted.first->second.valid = false;
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_texture_2d_group()
    {
        m_current_texture_group = -1;
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_tex2coord(const char **attributes, unsigned int num_attributes)
    {
        const auto group_it = m_texture_groups.find(m_current_texture_group);
        if (group_it == m_texture_groups.end())
            return true;

        float u = 0.f;
        float v = 0.f;
        if (!parse_3mf_float_attribute(attributes, num_attributes, U_ATTR, u) ||
            !parse_3mf_float_attribute(attributes, num_attributes, V_ATTR, v)) {
            group_it->second.valid = false;
            return true;
        }
        group_it->second.coords.emplace_back(u, v);
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_tex2coord()
    {
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_mesh(const char** attributes, unsigned int num_attributes)
    {
        // reset current geometry
        if (m_curr_object)
            m_curr_object->geometry.reset();
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_mesh()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_vertices(const char** attributes, unsigned int num_attributes)
    {
        // reset current vertices
        if (m_curr_object)
            m_curr_object->geometry.vertices.clear();
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_vertices()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_vertex(const char** attributes, unsigned int num_attributes)
    {
        // appends the vertex coordinates
        // missing values are set equal to ZERO
        if (m_curr_object)
            m_curr_object->geometry.vertices.emplace_back(
                m_unit_factor * bbs_get_attribute_value_float(attributes, num_attributes, X_ATTR),
                m_unit_factor * bbs_get_attribute_value_float(attributes, num_attributes, Y_ATTR),
                m_unit_factor * bbs_get_attribute_value_float(attributes, num_attributes, Z_ATTR));
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_vertex()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_triangles(const char** attributes, unsigned int num_attributes)
    {
        // reset current triangles
        if (m_curr_object) {
            m_curr_object->geometry.triangles.clear();
            m_curr_object->geometry.triangle_colors.clear();
        }
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_triangles()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_triangle(const char** attributes, unsigned int num_attributes)
    {
        // we are ignoring the following attributes:
        // p1
        // p2
        // p3
        // pid
        // see specifications

        // appends the triangle's vertices indices
        // missing values are set equal to ZERO
        if (m_curr_object) {
            m_curr_object->geometry.triangles.emplace_back(
                bbs_get_attribute_value_int(attributes, num_attributes, V1_ATTR),
                bbs_get_attribute_value_int(attributes, num_attributes, V2_ATTR),
                bbs_get_attribute_value_int(attributes, num_attributes, V3_ATTR));

            m_curr_object->geometry.append_triangle_attributes(
                m_curr_object->geometry.triangles.size() - 1, attributes, num_attributes);

            if (!m_is_bbl_3mf) {
                TriangleColorBinding binding;
                binding.group_id = bbs_get_attribute_value_charptr(attributes, num_attributes, PID_ATTR) != nullptr
                    ? bbs_get_attribute_value_int(attributes, num_attributes, PID_ATTR) : m_curr_object->pid;
                if (binding.group_id >= 0) {
                    binding.indices[0] = bbs_get_attribute_value_charptr(attributes, num_attributes, P1_ATTR) != nullptr
                        ? bbs_get_attribute_value_int(attributes, num_attributes, P1_ATTR) : m_curr_object->pindex;
                    binding.indices[1] = bbs_get_attribute_value_charptr(attributes, num_attributes, P2_ATTR) != nullptr
                        ? bbs_get_attribute_value_int(attributes, num_attributes, P2_ATTR) : binding.indices[0];
                    binding.indices[2] = bbs_get_attribute_value_charptr(attributes, num_attributes, P3_ATTR) != nullptr
                        ? bbs_get_attribute_value_int(attributes, num_attributes, P3_ATTR) : binding.indices[0];
                }
                auto &colors = m_curr_object->geometry.triangle_colors;
                if (binding.group_id >= 0 && colors.empty() && m_curr_object->geometry.triangles.size() > 1)
                    colors.resize(m_curr_object->geometry.triangles.size() - 1);
                if (binding.group_id >= 0 || !colors.empty())
                    colors.push_back(binding);
            }
            if (!m_texture_groups.empty() || !m_curr_object->geometry.image_texture_uvs.empty()) {
                m_curr_object->geometry.append_triangle_texture(
                    m_texture_groups, m_texture_resources,
                    m_curr_object->geometry.triangles.size() - 1, attributes, num_attributes);
            }
        }
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_triangle()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_components(const char** attributes, unsigned int num_attributes)
    {
        // reset current components
        if (m_curr_object)
            m_curr_object->components.clear();
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_components()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_component(const char** attributes, unsigned int num_attributes)
    {
        std::string path      = xml_unescape(bbs_get_attribute_value_string(attributes, num_attributes, PPATH_ATTR));
        int         object_id = bbs_get_attribute_value_int(attributes, num_attributes, OBJECTID_ATTR);
        Transform3d transform = bbs_get_transform_from_3mf_specs_string(bbs_get_attribute_value_string(attributes, num_attributes, TRANSFORM_ATTR));

        /*Id id = std::make_pair(m_sub_model_path, object_id);
        IdToModelObjectMap::iterator object_item = m_objects.find(id);
        if (object_item == m_objects.end()) {
            IdToAliasesMap::iterator alias_item = m_objects_aliases.find(id);
            if (alias_item == m_objects_aliases.end()) {
                add_error("Found component with invalid object id");
                return false;
            }
        }*/

        if (m_curr_object) {
            Id id = std::make_pair(m_sub_model_path.empty() ? path : m_sub_model_path, object_id);
            m_curr_object->components.emplace_back(id, transform);
        }

        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_component()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_build(const char** attributes, unsigned int num_attributes)
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_build()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_item(const char** attributes, unsigned int num_attributes)
    {
        // we are ignoring the following attributes
        // thumbnail
        // partnumber
        // pid
        // pindex
        // see specifications

        int object_id = bbs_get_attribute_value_int(attributes, num_attributes, OBJECTID_ATTR);
        std::string path = bbs_get_attribute_value_string(attributes, num_attributes, PPATH_ATTR);
        Transform3d transform = bbs_get_transform_from_3mf_specs_string(bbs_get_attribute_value_string(attributes, num_attributes, TRANSFORM_ATTR));
        const bool printable = bbs_get_attribute_value_bool(attributes, num_attributes, PRINTABLE_ATTR);
        const bool auto_drop = bbs_get_attribute_value_bool(attributes, num_attributes, AUTO_DROP_ATTR);

        return !m_load_model || _create_object_instance(path, object_id, transform, printable, auto_drop, 1);
    }

    bool _BBS_3MF_Importer::_handle_end_item()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_metadata(const char** attributes, unsigned int num_attributes)
    {
        m_curr_characters.clear();

        std::string name = bbs_get_attribute_value_string(attributes, num_attributes, NAME_ATTR);
        if (!name.empty()) {
            m_curr_metadata_name = name;
        }

        return true;
    }

    inline static void check_painting_version(unsigned int loaded_version, unsigned int highest_supported_version, const std::string &error_msg)
    {
        if (loaded_version > highest_supported_version)
            throw version_error(error_msg);
    }

    bool _BBS_3MF_Importer::_handle_end_metadata()
    {
        if ((m_curr_metadata_name == BBS_3MF_VERSION)||(m_curr_metadata_name == BBS_3MF_VERSION1)) {
            //m_is_bbl_3mf = true;
            m_version = (unsigned int)atoi(m_curr_characters.c_str());
            /*if (m_check_version && (m_version > VERSION_BBS_3MF_COMPATIBLE)) {
                // std::string msg = _(L("The selected 3mf file has been saved with a newer version of " + std::string(SLIC3R_APP_NAME) + " and is not compatible."));
                // throw version_error(msg.c_str());
                const std::string msg = (boost::format(_(L("The selected 3mf file has been saved with a newer version of %1% and is not compatible."))) % std::string(SLIC3R_APP_NAME)).str();
                throw version_error(msg);
            }*/
        } else if (m_curr_metadata_name == BBL_APPLICATION_TAG) {
            // Generator application of the 3MF.
            // SLIC3R_APP_KEY - CREALITYPRINT_VERSION
            if (boost::starts_with(m_curr_characters, "BambuStudio-")) {
                m_is_bbl_3mf = true;
                m_bambuslicer_generator_version = Semver::parse(m_curr_characters.substr(12));
            }
            else if (boost::starts_with(m_curr_characters, "OrcaSlicer-")) {
                m_is_bbl_3mf = true;
                m_bambuslicer_generator_version = Semver::parse(m_curr_characters.substr(11));
			}
            else if (boost::starts_with(m_curr_characters, "Creality_Print V")) {
                m_is_bbl_3mf = true;
                // Creality_Print V6.0.0.75 Alpha
                std::regex versionRegex(R"(V(\d+\.\d+\.\d+))");
                std::smatch matches;
                if (std::regex_search(m_curr_characters, matches, versionRegex)) {
                     m_bambuslicer_generator_version = Semver::parse( matches[1]);
                     Semver file_version = *m_bambuslicer_generator_version;
                     if(file_version.maj()<=5)
                    {
                            m_is_oldcreality_3mf = true;
                        }
                } else {
                    m_bambuslicer_generator_version = Semver::parse("0.0.0");
                    //std::cout << "未找到版本号。" << std::endl;
                }

            }
            else if (boost::starts_with(m_curr_characters, "Creality_Tools V"))
            {

            }
        //TODO: currently use version 0, no need to load&&save this string
        /*} else if (m_curr_metadata_name == BBS_FDM_SUPPORTS_PAINTING_VERSION) {
            m_fdm_supports_painting_version = (unsigned int) atoi(m_curr_characters.c_str());
            check_painting_version(m_fdm_supports_painting_version, FDM_SUPPORTS_PAINTING_VERSION,
                _(L("The selected 3MF contains FDM supports painted object using a newer version of CrealityPrint and is not compatible.")));
        } else if (m_curr_metadata_name == BBS_SEAM_PAINTING_VERSION) {
            m_seam_painting_version = (unsigned int) atoi(m_curr_characters.c_str());
            check_painting_version(m_seam_painting_version, SEAM_PAINTING_VERSION,
                _(L("The selected 3MF contains seam painted object using a newer version of CrealityPrint and is not compatible.")));
        } else if (m_curr_metadata_name == BBS_MM_PAINTING_VERSION) {
            m_mm_painting_version = (unsigned int) atoi(m_curr_characters.c_str());
            check_painting_version(m_mm_painting_version, MM_PAINTING_VERSION,
                _(L("The selected 3MF contains multi-material painted object using a newer version of CrealityPrint and is not compatible.")));*/
        } else if (m_curr_metadata_name == BBL_MODEL_ID_TAG) {
            m_model_id = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_MODEL_NAME_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found model name = " << m_curr_characters;
            model_info.model_name = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_ORIGIN_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found model name = " << m_curr_characters;
            model_info.origin = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_DESIGNER_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found designer = " << m_curr_characters;
            m_designer = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_DESIGNER_USER_ID_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found designer_user_id = " << m_curr_characters;
            m_designer_user_id = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_DESIGNER_COVER_FILE_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found designer_cover = " << m_curr_characters;
            model_info.cover_file = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_DESCRIPTION_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found description = " << m_curr_characters;
            model_info.description = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_LICENSE_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found license = " << m_curr_characters;
            model_info.license = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_COPYRIGHT_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found CopyRight = " << m_curr_characters;
            model_info.copyright = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_COPYRIGHT_NORMATIVE_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found Copyright = " << m_curr_characters;
            model_info.copyright = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_REGION_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found region = " << m_curr_characters;
            m_contry_code = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_PROFILE_TITLE_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found profile_title = " << m_curr_characters;
            m_profile_title = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_PROFILE_COVER_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found profile_cover = " << m_curr_characters;
            m_profile_cover = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_PROFILE_DESCRIPTION_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found profile_description = " << m_curr_characters;
            m_Profile_description = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_PROFILE_USER_ID_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found profile_user_id = " << m_curr_characters;
            m_profile_user_id = xml_unescape(m_curr_characters);
        }else if (m_curr_metadata_name == BBL_PROFILE_USER_NAME_TAG) {
            BOOST_LOG_TRIVIAL(trace) << "design_info, load_3mf found profile_user_name = " << m_curr_characters;
            m_profile_user_name = xml_unescape(m_curr_characters);
        } else if (m_curr_metadata_name == BBL_CREATION_DATE_TAG) {
            ;
        } else if (m_curr_metadata_name == BBL_MODIFICATION_TAG) {
            ;
        } else {
            ;
        }
        if (!m_curr_metadata_name.empty()) {
            BOOST_LOG_TRIVIAL(info) << "load_3mf found metadata key = " << m_curr_metadata_name << ", value = " << xml_unescape(m_curr_characters);
            model_info.metadata_items[m_curr_metadata_name] = xml_unescape(m_curr_characters);
        }

        return true;
    }

    struct TextConfigurationSerialization
    {
    public:
        TextConfigurationSerialization() = delete;
                
        using TypeToName = boost::bimap<EmbossStyle::Type, std::string_view>;
        static const TypeToName type_to_name;

        using HorizontalAlignToName = boost::bimap<FontProp::HorizontalAlign, std::string_view>;
        static const HorizontalAlignToName horizontal_align_to_name;

        using VerticalAlignToName = boost::bimap<FontProp::VerticalAlign, std::string_view>;
        static const VerticalAlignToName vertical_align_to_name;
        
        static EmbossStyle::Type get_type(std::string_view type) {
            const auto& to_type = TextConfigurationSerialization::type_to_name.right;
            auto type_item = to_type.find(type);
            assert(type_item != to_type.end());
            if (type_item == to_type.end()) return EmbossStyle::Type::undefined;
            return type_item->second;        
        }

        static std::string_view get_name(EmbossStyle::Type type) {
            const auto& to_name = TextConfigurationSerialization::type_to_name.left;
            auto type_name = to_name.find(type);
            assert(type_name != to_name.end());
            if (type_name == to_name.end()) return "unknown type";
            return type_name->second;
        }

        static void to_xml(std::stringstream &stream, const TextConfiguration &tc);
        static std::optional<TextConfiguration> read(const char **attributes, unsigned int num_attributes);
        static EmbossShape read_old(const char **attributes, unsigned int num_attributes);
    };

    bool _BBS_3MF_Importer::_handle_start_text_configuration(const char **attributes, unsigned int num_attributes)
    {
        IdToMetadataMap::iterator object = m_objects_metadata.find(m_curr_config.object_id);
        if (object == m_objects_metadata.end()) {
            add_error("Can not assign volume mesh to a valid object");
            return false;
        }
        if (object->second.volumes.empty()) {
            add_error("Can not assign mesh to a valid volume");
            return false;
        }
        ObjectMetadata::VolumeMetadata& volume = object->second.volumes.back();
        volume.text_configuration = TextConfigurationSerialization::read(attributes, num_attributes);
        if (!volume.text_configuration.has_value())
            return false;

        // Is 3mf version with shapes?
        if (volume.shape_configuration.has_value())
            return true;

        // Back compatibility for 3mf version without shapes
        volume.shape_configuration = TextConfigurationSerialization::read_old(attributes, num_attributes);
        return true;
    }

    // Definition of read/write method for EmbossShape
    static void to_xml(std::stringstream &stream, const EmbossShape &es, const ModelVolume &volume, mz_zip_archive &archive);
    static std::optional<EmbossShape> read_emboss_shape(const char **attributes, unsigned int num_attributes);

    bool _BBS_3MF_Importer::_handle_start_shape_configuration(const char **attributes, unsigned int num_attributes)
    {
        IdToMetadataMap::iterator object = m_objects_metadata.find(m_curr_config.object_id);
        if (object == m_objects_metadata.end()) {
            add_error("Can not assign volume mesh to a valid object");
            return false;
        }
        auto &volumes = object->second.volumes;
        if (volumes.empty()) {
            add_error("Can not assign mesh to a valid volume");
            return false;
        }
        ObjectMetadata::VolumeMetadata &volume = volumes.back();
        volume.shape_configuration = read_emboss_shape(attributes, num_attributes);
        if (!volume.shape_configuration.has_value())
            return false;

        // Fill svg file content into shape_configuration
        std::optional<EmbossShape::SvgFile> &svg = volume.shape_configuration->svg_file;
        if (!svg.has_value())
            return true; // do not contain svg file

        const std::string &path = svg->path_in_3mf;
        if (path.empty()) 
            return true; // do not contain svg file

        auto it = m_path_to_emboss_shape_files.find(path);
        if (it == m_path_to_emboss_shape_files.end())
            return true; // svg file is not loaded yet

        svg->file_data = it->second;
        return true;
    }

    bool _BBS_3MF_Importer::_create_object_instance(std::string const & path, int object_id, const Transform3d& transform, const bool printable, const bool auto_drop, unsigned int recur_counter)
    {
        static const unsigned int MAX_RECURSIONS = 10;

        // escape from circular aliasing
        if (recur_counter > MAX_RECURSIONS) {
            add_error("Too many recursions");
            return false;
        }

        Id id{path, object_id};
        IdToCurrentObjectMap::iterator it = m_current_objects.find(id);
        if (it == m_current_objects.end()) {
            add_error("can not find object id " + std::to_string(object_id) + " to builditem");
            return false;
        }

        IdToModelObjectMap::iterator object_item = m_objects.find(id);
        if (object_item == m_objects.end()) {
            //add object
            CurrentObject& current_object = it->second;
            int object_index =  (int)m_model->objects.size();
            ModelObject* model_object = m_model->add_object();
            if (model_object == nullptr) {
                add_error("Unable to create object for builditem, id " + std::to_string(object_id));
                return false;
            }
            m_objects.insert({ id, object_index });
            current_object.model_object_idx = object_index;
            current_object.object = model_object;
            
            // BBS: Pass UUID from 3MF to ModelObject
            model_object->uuid = current_object.uuid;
            
            // BBS: Debug log for UUID verification
            BOOST_LOG_TRIVIAL(warning) << "[UUID-Debug] ModelObject created: id=" << object_id << ", uuid=" << model_object->uuid;

            ModelInstance* instance = m_model->objects[object_index]->add_instance();
            if (instance == nullptr) {
                add_error("error when add object instance for id " + std::to_string(object_id));
                return false;
            }
            instance->printable = printable;
            instance->auto_drop = auto_drop;

            m_instances.emplace_back(instance, transform);

            if (m_is_bbl_3mf && boost::ends_with(current_object.uuid, OBJECT_UUID_SUFFIX)) {
                std::istringstream iss(current_object.uuid);
                int backup_id;
                if (iss >> std::hex >> backup_id) {
                    m_model->set_object_backup_id(*model_object, backup_id);
                }
            }
            /*if (!current_object.geometry.empty()) {
            }
            else if (!current_object.components.empty()) {
                 // recursively process nested components
                for (const Component& component : it->second) {
                    if (!_create_object_instance(path, component.object_id, transform * component.transform, printable, recur_counter + 1))
                        return false;
                }
            }
            else {
                add_error("can not construct build items with invalid object, id " + std::to_string(object_id));
                return false;
            }*/
        }
        else {
            //add instance
            ModelInstance* instance = m_model->objects[object_item->second]->add_instance();
            if (instance == nullptr) {
                add_error("error when add object instance for id " + std::to_string(object_id));
                return false;
            }
            instance->printable = printable;
            instance->auto_drop = auto_drop;

            m_instances.emplace_back(instance, transform);
        }

        /*if (it->second.size() == 1 && it->second[0].object_id == object_id) {
            // aliasing to itself

            IdToModelObjectMap::iterator object_item = m_objects.find(id);
            if (object_item == m_objects.end() || object_item->second == -1) {
                add_error("Found invalid object");
                return false;
            }
            else {
                ModelInstance* instance = m_model->objects[object_item->second]->add_instance();
                if (instance == nullptr) {
                    add_error("Unable to add object instance");
                    return false;
                }
                instance->printable = printable;

                m_instances.emplace_back(instance, transform);
            }
        }
        else {
            // recursively process nested components
            for (const Component& component : it->second) {
                if (!_create_object_instance(path, component.object_id, transform * component.transform, printable, recur_counter + 1))
                    return false;
            }
        }*/

        return true;
    }

    void _BBS_3MF_Importer::_apply_transform(ModelInstance& instance, const Transform3d& transform)
    {
        Slic3r::Geometry::Transformation t(transform);
        // invalid scale value, return
        if (!t.get_scaling_factor().all())
            return;

        instance.set_transformation(t);
    }

    bool _BBS_3MF_Importer::_handle_start_config(const char** attributes, unsigned int num_attributes)
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_config()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_config_object(const char** attributes, unsigned int num_attributes)
    {
        if (m_parsing_slice_info)
            return true;
        int object_id = bbs_get_attribute_value_int(attributes, num_attributes, ID_ATTR);
        IdToMetadataMap::iterator object_item = m_objects_metadata.find(object_id);
        if (object_item != m_objects_metadata.end()) {
            add_error("Duplicated object id: " + std::to_string(object_id) + " in model_settings.config");
            return false;
        }

        // Added because of github #3435, currently not used by PrusaSlicer
        // int instances_count_id = bbs_get_attribute_value_int(attributes, num_attributes, INSTANCESCOUNT_ATTR);

        m_objects_metadata.insert({ object_id, ObjectMetadata() });
        m_curr_config.object_id = object_id;
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_config_object()
    {
        m_curr_config.object_id = -1;
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_config_volume(const char** attributes, unsigned int num_attributes)
    {
        IdToMetadataMap::iterator object = m_objects_metadata.find(m_curr_config.object_id);
        if (object == m_objects_metadata.end()) {
            add_error("can not find object for part, id " + std::to_string(m_curr_config.object_id) );
            return false;
        }

        m_curr_config.volume_id = (int)object->second.volumes.size();

        unsigned int first_triangle_id = (unsigned int)bbs_get_attribute_value_int(attributes, num_attributes, FIRST_TRIANGLE_ID_ATTR);
        unsigned int last_triangle_id = (unsigned int)bbs_get_attribute_value_int(attributes, num_attributes, LAST_TRIANGLE_ID_ATTR);

        //BBS: refine the part type logic
        std::string subtype_str = bbs_get_attribute_value_string(attributes, num_attributes, SUBTYPE_ATTR);
        ModelVolumeType type = ModelVolume::type_from_string(subtype_str);
        std::string part_guid = bbs_get_attribute_value_string(attributes, num_attributes, PART_GUID_KEY);

        int subbject_id = bbs_get_attribute_value_int(attributes, num_attributes, ID_ATTR);

        if (last_triangle_id > 0)
            object->second.volumes.emplace_back(first_triangle_id, last_triangle_id, type);
        else
            object->second.volumes.emplace_back(subbject_id, type);
        if (!part_guid.empty())
            object->second.volumes.back().metadata.emplace_back(PART_GUID_KEY, std::move(part_guid));
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_config_volume_mesh(const char** attributes, unsigned int num_attributes)
    {
        IdToMetadataMap::iterator object = m_objects_metadata.find(m_curr_config.object_id);
        if (object == m_objects_metadata.end()) {
            add_error("can not find object for mesh_stats, id " + std::to_string(m_curr_config.object_id) );
            return false;
        }
        if ((m_curr_config.volume_id == -1) || ((object->second.volumes.size() - 1) < m_curr_config.volume_id)) {
            add_error("can not find part for mesh_stats");
            return false;
        }

        ObjectMetadata::VolumeMetadata& volume = object->second.volumes[m_curr_config.volume_id];

        int edges_fixed         = bbs_get_attribute_value_int(attributes, num_attributes, MESH_STAT_EDGES_FIXED       );
        int degenerate_facets   = bbs_get_attribute_value_int(attributes, num_attributes, MESH_STAT_DEGENERATED_FACETS);
        int facets_removed      = bbs_get_attribute_value_int(attributes, num_attributes, MESH_STAT_FACETS_REMOVED    );
        int facets_reversed     = bbs_get_attribute_value_int(attributes, num_attributes, MESH_STAT_FACETS_RESERVED   );
        int backwards_edges     = bbs_get_attribute_value_int(attributes, num_attributes, MESH_STAT_BACKWARDS_EDGES   );

        volume.mesh_stats = { edges_fixed, degenerate_facets, facets_removed, facets_reversed, backwards_edges };

        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_config_volume()
    {
        m_curr_config.volume_id = -1;
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_config_volume_mesh()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_config_metadata(const char** attributes, unsigned int num_attributes)
    {
        //std::string type = bbs_get_attribute_value_string(attributes, num_attributes, TYPE_ATTR);
        std::string key = bbs_get_attribute_value_string(attributes, num_attributes, KEY_ATTR);
        std::string value = bbs_get_attribute_value_string(attributes, num_attributes, VALUE_ATTR);

        if ((m_curr_plater == nullptr)&&!m_parsing_slice_info)
        {
            IdToMetadataMap::iterator object = m_objects_metadata.find(m_curr_config.object_id);
            if (object == m_objects_metadata.end()) {
                add_error("Cannot find object for metadata, id " + std::to_string(m_curr_config.object_id));
                return false;
            }
            if (m_curr_config.volume_id == -1)
                object->second.metadata.emplace_back(key, value);
            else {
                if (size_t(m_curr_config.volume_id) < object->second.volumes.size())
                    object->second.volumes[m_curr_config.volume_id].metadata.emplace_back(key, value);
            }
        }
        else
        {
            //plater
            if (key == PLATERID_ATTR)
            {
                m_curr_plater->plate_index = atoi(value.c_str());
            }
            else if (key == PLATER_NAME_ATTR) {
                m_curr_plater->plate_name = xml_unescape(value.c_str());
            }
            else if (key == LOCK_ATTR)
            {
                std::istringstream(value) >> std::boolalpha >> m_curr_plater->locked;
            }
            else if (key == BED_TYPE_ATTR)
            {
                BedType bed_type = BedType::btPC;
                ConfigOptionEnum<BedType>::from_string(value, bed_type);
                m_curr_plater->config.set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(bed_type));
            }
            else if (key == PRINT_SEQUENCE_ATTR)
            {
                PrintSequence print_sequence = PrintSequence::ByLayer;
                ConfigOptionEnum<PrintSequence>::from_string(value, print_sequence);
                m_curr_plater->config.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(print_sequence));
            }
            else if (key == FIRST_LAYER_SEQUENCE_CHOICE_ATTR) {
                LayerSeq sequence_choice = flsAuto;
                ConfigOptionEnum<LayerSeq>::from_string(value, sequence_choice);
                m_curr_plater->config.set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(sequence_choice));
            }
            else if (key == FIRST_LAYER_PRINT_SEQUENCE_ATTR || key == OTHER_LAYERS_PRINT_SEQUENCE_ATTR) {
                // CP 5.x wrote comma-separated first-layer IDs while later writers use spaces.
                if (key == FIRST_LAYER_PRINT_SEQUENCE_ATTR && is_legacy_creality_project())
                    std::replace(value.begin(), value.end(), ',', ' ');
                std::istringstream stream(value);
                std::vector<int> order;
                int id;
                while (stream >> id)
                    order.push_back(id);
                m_curr_plater->config.set_key_value(key, new ConfigOptionInts(std::move(order)));
            }
            else if (key == OTHER_LAYERS_SEQUENCE_CHOICE_ATTR) {
                LayerSeq sequence_choice = flsAuto;
                ConfigOptionEnum<LayerSeq>::from_string(value, sequence_choice);
                m_curr_plater->config.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(sequence_choice));
            }
            else if (key == "filament_maps" && !m_parsing_slice_info) {
                std::istringstream values(value);
                m_curr_plater->source_filament_maps.assign(std::istream_iterator<int>(values), std::istream_iterator<int>());
            }
            else if (key == OTHER_LAYERS_PRINT_SEQUENCE_NUMS_ATTR) {
                m_curr_plater->config.set_key_value("other_layers_print_sequence_nums", new ConfigOptionInt(stoi(value)));
            }
            else if (key == SPIRAL_VASE_MODE) {
                bool spiral_mode = false;
                std::istringstream(value) >> std::boolalpha >> spiral_mode;
                m_curr_plater->config.set_key_value("spiral_mode", new ConfigOptionBool(spiral_mode));
            }
            else if (key == GCODE_FILE_ATTR)
            {
                m_curr_plater->gcode_file = value;
            }
            else if (key == THUMBNAIL_FILE_ATTR)
            {
                m_curr_plater->thumbnail_file = value;
            }
            else if (key == NO_LIGHT_THUMBNAIL_FILE_ATTR)
            {
                m_curr_plater->no_light_thumbnail_file = value;
            }
            else if (key == TOP_FILE_ATTR)
            {
                m_curr_plater->top_file = value;
            }
            else if (key == PICK_FILE_ATTR)
            {
                m_curr_plater->pick_file = value;
            }
            //else if (key == PATTERN_FILE_ATTR)
            //{
            //    m_curr_plater->pattern_file = value;
            //}
            else if (key == PATTERN_BBOX_FILE_ATTR)
            {
                m_curr_plater->pattern_bbox_file = value;
            }
            else if (key == INSTANCEID_ATTR)
            {
                m_curr_instance.instance_id = atoi(value.c_str());
            }
            else if (key == IDENTIFYID_ATTR)
            {
                m_curr_instance.identify_id = atoi(value.c_str());
            }
            else if (key == OBJECT_ID_ATTR)
            {
                m_curr_instance.object_id = atoi(value.c_str());
                /*int obj_id = atoi(value.c_str());
                m_curr_instance.object_id = -1;
                IndexToPathMap::iterator index_iter = m_index_paths.find(obj_id);
                if (index_iter == m_index_paths.end()) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__
                        << boost::format(", can not find object for plate's item, id=%1%, skip this object")%obj_id;
                    return true;
                }
                Id temp_id = std::make_pair(index_iter->second, index_iter->first);
                IdToModelObjectMap::iterator object_item = m_objects.find(temp_id);
                if (object_item == m_objects.end()) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__
                        << boost::format(", can not find object for plate's item, ID <%1%, %2%>, skip this object")%index_iter->second %index_iter->first;
                    return true;
                }
                m_curr_instance.object_id = object_item->second;*/
            }
            else if (key == PLATE_IDX_ATTR)
            {
                int plate_index = atoi(value.c_str());
                std::map<int, PlateData*>::iterator it = m_plater_data.find(plate_index);
                if (it != m_plater_data.end())
                    m_curr_plater = it->second;
            }
            else if (key == SLICE_PREDICTION_ATTR)
            {
                if (m_curr_plater)
                    m_curr_plater->gcode_prediction = value;
            }
            else if (key == SLICE_WEIGHT_ATTR)
            {
                if (m_curr_plater)
                    m_curr_plater->gcode_weight = value;
            }
            else if (key == OUTSIDE_ATTR)
            {
                if (m_curr_plater)
                    std::istringstream(value) >> std::boolalpha >> m_curr_plater->toolpath_outside;
            }
            else if (key == SUPPORT_USED_ATTR)
            {
                if (m_curr_plater)
                    std::istringstream(value) >> std::boolalpha >> m_curr_plater->is_support_used;
            }
            else if (key == LABEL_OBJECT_ENABLED_ATTR)
            {
                if (m_curr_plater)
                    std::istringstream(value) >> std::boolalpha >> m_curr_plater->is_label_object_enabled;
            }
            else if (key == PRINTER_MODEL_ID_ATTR)
            {
                if (m_curr_plater)
                    m_curr_plater->printer_model_id = value;
            }
            else if (key == NOZZLE_DIAMETERS_ATTR)
            {
                if (m_curr_plater)
                    m_curr_plater->nozzle_diameters = value;
            }
        }

        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_config_metadata()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_config_filament(const char** attributes, unsigned int num_attributes)
    {
        if (m_curr_plater) {
            std::string id = bbs_get_attribute_value_string(attributes, num_attributes, FILAMENT_ID_TAG);
            std::string type = bbs_get_attribute_value_string(attributes, num_attributes, FILAMENT_TYPE_TAG);
            std::string color = bbs_get_attribute_value_string(attributes, num_attributes, FILAMENT_COLOR_TAG);
            std::string used_m = bbs_get_attribute_value_string(attributes, num_attributes, FILAMENT_USED_M_TAG);
            std::string used_g = bbs_get_attribute_value_string(attributes, num_attributes, FILAMENT_USED_G_TAG);
            std::string filament_id = bbs_get_attribute_value_string(attributes, num_attributes, FILAMENT_TRAY_INFO_ID_TAG);
            FilamentInfo filament_info;
            filament_info.id = atoi(id.c_str()) - 1;
            filament_info.type = type;
            filament_info.color = color;
            filament_info.used_m = atof(used_m.c_str());
            filament_info.used_g = atof(used_g.c_str());
            filament_info.filament_id = filament_id;
            m_curr_plater->slice_filaments_info.push_back(filament_info);
        }
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_config_filament()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_config_warning(const char** attributes, unsigned int num_attributes)
    {
        if (m_curr_plater) {
            std::string msg     = bbs_get_attribute_value_string(attributes, num_attributes, WARNING_MSG_TAG);
            std::string lvl_str = bbs_get_attribute_value_string(attributes, num_attributes, "level");
            GCodeProcessorResult::SliceWarning sw;
            sw.msg = msg;
            try {
                sw.level = atoi(lvl_str.c_str());
            }
            catch(...) {
            };

            m_curr_plater->warnings.push_back(sw);
        }
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_config_warning()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_config_plater(const char** attributes, unsigned int num_attributes)
    {
        if (!m_parsing_slice_info) {
            m_curr_plater = new PlateData();
        }

        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_config_plater()
    {
        if (!m_curr_plater)
        {
            add_error("_handle_end_config_plater: don't find plate created before");
            return false;
        }
        if (m_parsing_slice_info)
        {
            return true;
        }
        // Creality 3mf files have a bug
        if(m_curr_plater->plate_index<0)
        {
            m_curr_plater->plate_index = 0;
        }
        while(m_curr_plater->plate_index==0||m_plater_data.count(m_curr_plater->plate_index)>0)
        {
            m_curr_plater->plate_index++;
        }

        m_plater_data.emplace(m_curr_plater->plate_index, m_curr_plater);
        
            
        m_curr_plater = nullptr;
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_config_plater_instance(const char** attributes, unsigned int num_attributes)
    {
        if (!m_curr_plater)
        {
            add_error("_handle_start_config_plater_instance: don't find plate created before");
            return false;
        }

        //do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_config_plater_instance()
    {
        if (!m_curr_plater)
        {
            add_error("_handle_end_config_plater_instance: don't find plate created before");
            return false;
        }
        if ((m_curr_instance.object_id == -1) || (m_curr_instance.instance_id == -1))
        {
            //add_error("invalid object id/instance id");
            //skip this instance
            m_curr_instance.object_id = m_curr_instance.instance_id = -1;
            m_curr_instance.identify_id = 0;
            return true;
        }

        m_curr_plater->obj_inst_map.emplace(m_curr_instance.object_id, std::make_pair(m_curr_instance.instance_id, m_curr_instance.identify_id));
        m_curr_instance.object_id = m_curr_instance.instance_id = -1;
        m_curr_instance.identify_id = 0;
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_assemble(const char** attributes, unsigned int num_attributes)
    {
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_assemble()
    {
        //do nothing
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_assemble_item(const char** attributes, unsigned int num_attributes)
    {
        if (!m_load_model) return true;

        auto parse_index = [attributes, num_attributes](const char *key, int &value) {
            const char *text = bbs_get_attribute_value_charptr(attributes, num_attributes, key);
            if (text == nullptr)
                return false;
            const char *end = text + ::strlen(text);
            const char *iter = text;
            value = -1;
            return boost::spirit::qi::parse(iter, end, boost::spirit::qi::int_, value) &&
                   iter == end && value >= 0;
        };

        int object_id = -1;
        if (!parse_index(OBJECT_ID_ATTR, object_id)) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": skipping assemble_item with missing or invalid object_id";
            return true;
        }

        IndexToPathMap::iterator index_iter = m_index_paths.find(object_id);
        if (index_iter == m_index_paths.end()) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": skipping assemble_item for unknown object id " << object_id;
            return true;
        }
        Id temp_id = std::make_pair(index_iter->second, index_iter->first);
        IdToModelObjectMap::iterator object_item = m_objects.find(temp_id);
        if (object_item == m_objects.end()) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": skipping assemble_item for unavailable object id " << object_id;
            return true;
        }
        object_id = object_item->second;

        const char *transform_text = bbs_get_attribute_value_charptr(attributes, num_attributes, TRANSFORM_ATTR);
        if (transform_text == nullptr || *transform_text == '\0') {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": skipping assemble_item without a transform";
            return true;
        }
        auto valid_numeric_vector = [](const char *text, size_t expected_size) {
            std::vector<std::string> values;
            boost::split(values, text, boost::is_any_of(" "), boost::token_compress_on);
            if (values.size() != expected_size)
                return false;
            for (const std::string &token : values) {
                const char *iter = token.c_str();
                const char *end = iter + token.size();
                double value = 0.0;
                const auto parsed = fast_float::from_chars(iter, end, value);
                if (parsed.ec != std::errc() || parsed.ptr != end || !std::isfinite(value))
                    return false;
            }
            return true;
        };
        if (!valid_numeric_vector(transform_text, 12)) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": skipping assemble_item with an invalid transform";
            return true;
        }
        const char *offset_text = bbs_get_attribute_value_charptr(attributes, num_attributes, OFFSET_ATTR);
        if (offset_text != nullptr && *offset_text != '\0' && !valid_numeric_vector(offset_text, 3)) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": skipping assemble_item with an invalid offset";
            return true;
        }
        Transform3d transform = bbs_get_transform_from_3mf_specs_string(transform_text);
        Vec3d ofs2ass = bbs_get_offset_from_3mf_specs_string(offset_text == nullptr ? "" : offset_text);
        const bool has_volume_id = bbs_get_attribute_value_charptr(attributes, num_attributes, VOLUMEID_ATTR) != nullptr;
        int target_id = -1;
        if (!parse_index(has_volume_id ? VOLUMEID_ATTR : INSTANCEID_ATTR, target_id)) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": skipping assemble_item with missing or invalid "
                                       << (has_volume_id ? VOLUMEID_ATTR : INSTANCEID_ATTR);
            return true;
        }
        if (object_id >= 0 && object_id < int(m_model->objects.size())) {
            if (has_volume_id) {
                m_pending_volume_assemble.push_back({object_id, target_id, transform});
            } else {
                ModelObject *object = m_model->objects[object_id];
                if (target_id < int(object->instances.size())) {
                    object->instances[target_id]->set_assemble_from_transform(transform);
                    object->instances[target_id]->set_offset_to_assembly(ofs2ass);
                } else {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": skipping assemble_item with invalid instance id " << target_id;
                }
            }
        } else {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": skipping assemble_item with invalid model object index " << object_id;
        }
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_assemble_item()
    {
        return true;
    }

    bool _BBS_3MF_Importer::_handle_start_text_info_item(const char **attributes, unsigned int num_attributes)
    {
        IdToMetadataMap::iterator object = m_objects_metadata.find(m_curr_config.object_id);
        if (object == m_objects_metadata.end()) {
            add_error("can not find object for text_info, id " + std::to_string(m_curr_config.object_id));
            return false;
        }
        if ((m_curr_config.volume_id == -1) || ((object->second.volumes.size() - 1) < m_curr_config.volume_id)) {
            add_error("can not find part for text_info");
            return false;
        }

        ObjectMetadata::VolumeMetadata &volume = object->second.volumes[m_curr_config.volume_id];

        if (volume.text_configuration.has_value()) {
            add_error("Both text_info and text_configuration found, ignore legacy text_info");
            return true;
        }

        // TODO: Orca: support legacy text info
        /*
        TextInfo text_info;
        text_info.m_text      = xml_unescape(bbs_get_attribute_value_string(attributes, num_attributes, TEXT_ATTR));
        text_info.m_font_name = bbs_get_attribute_value_string(attributes, num_attributes, FONT_NAME_ATTR);

        text_info.m_curr_font_idx = bbs_get_attribute_value_int(attributes, num_attributes, FONT_INDEX_ATTR);

        text_info.m_font_size = bbs_get_attribute_value_float(attributes, num_attributes, FONT_SIZE_ATTR);
        text_info.m_thickness = bbs_get_attribute_value_float(attributes, num_attributes, THICKNESS_ATTR);
        text_info.m_embeded_depth = bbs_get_attribute_value_float(attributes, num_attributes, EMBEDED_DEPTH_ATTR);
        text_info.m_rotate_angle  = bbs_get_attribute_value_float(attributes, num_attributes, ROTATE_ANGLE_ATTR);
        text_info.m_text_gap      = bbs_get_attribute_value_float(attributes, num_attributes, TEXT_GAP_ATTR);

        text_info.m_bold      = bbs_get_attribute_value_int(attributes, num_attributes, BOLD_ATTR);
        text_info.m_italic    = bbs_get_attribute_value_int(attributes, num_attributes, ITALIC_ATTR);
        text_info.m_is_surface_text = bbs_get_attribute_value_int(attributes, num_attributes, SURFACE_TEXT_ATTR);
        text_info.m_keep_horizontal = bbs_get_attribute_value_int(attributes, num_attributes, KEEP_HORIZONTAL_ATTR);

        text_info.m_rr.mesh_id = bbs_get_attribute_value_int(attributes, num_attributes, HIT_MESH_ATTR);

        std::string hit_pos = bbs_get_attribute_value_string(attributes, num_attributes, HIT_POSITION_ATTR);
        if (!hit_pos.empty())
            text_info.m_rr.hit = get_vec3_from_string(hit_pos);

        std::string hit_normal = bbs_get_attribute_value_string(attributes, num_attributes, HIT_NORMAL_ATTR);
        if (!hit_normal.empty())
            text_info.m_rr.normal = get_vec3_from_string(hit_normal);

        volume.text_info = text_info;*/
        return true;
    }

    bool _BBS_3MF_Importer::_handle_end_text_info_item()
    {
        return true;
    }

    void XMLCALL _BBS_3MF_Importer::_handle_start_relationships_element(void* userData, const char* name, const char** attributes)
    {
        _BBS_3MF_Importer* importer = (_BBS_3MF_Importer*)userData;
        if (importer != nullptr)
            importer->_handle_start_relationships_element(name, attributes);
    }

    void XMLCALL _BBS_3MF_Importer::_handle_end_relationships_element(void* userData, const char* name)
    {
        _BBS_3MF_Importer* importer = (_BBS_3MF_Importer*)userData;
        if (importer != nullptr)
            importer->_handle_end_relationships_element(name);
    }

    void _BBS_3MF_Importer::_handle_start_relationships_element(const char* name, const char** attributes)
    {
        if (m_xml_parser == nullptr)
            return;

        bool res = true;
        unsigned int num_attributes = (unsigned int)XML_GetSpecifiedAttributeCount(m_xml_parser);

        if (::strcmp(RELATIONSHIP_TAG, name) == 0)
            res = _handle_start_relationship(attributes, num_attributes);

        m_curr_characters.clear();
        if (!res)
            _stop_xml_parser();
    }

    void _BBS_3MF_Importer::_handle_end_relationships_element(const char* name)
    {
        if (m_xml_parser == nullptr)
            return;

        bool res = true;

        if (!res)
            _stop_xml_parser();
    }

    bool _BBS_3MF_Importer::_handle_start_relationship(const char** attributes, unsigned int num_attributes)
    {
        std::string path = bbs_get_attribute_value_string(attributes, num_attributes, TARGET_ATTR);
        std::string type = bbs_get_attribute_value_string(attributes, num_attributes, RELS_TYPE_ATTR);
        if (boost::starts_with(type, "http://schemas.microsoft.com/3dmanufacturing/") && boost::ends_with(type, "3dmodel")) {
            if (m_start_part_path.empty()) m_start_part_path = path;
            else m_sub_model_paths.push_back(path);
        } else if (boost::starts_with(type, "http://schemas.openxmlformats.org/") && boost::ends_with(type, "thumbnail")) {
            if (boost::algorithm::ends_with(path, ".png"))
                m_thumbnail_path = path;
        } else if (boost::starts_with(type, "http://schemas.bambulab.com/") && boost::ends_with(type, "cover-thumbnail-middle")) {
            m_thumbnail_middle = path;
        } else if (boost::starts_with(type, "http://schemas.bambulab.com/") && boost::ends_with(type, "cover-thumbnail-small")) {
            m_thumbnail_small = path;
        }
        return true;
    }

    void _BBS_3MF_Importer::_load_referenced_texture_images(mz_zip_archive &archive)
    {
        auto requests_image_texture = [](const ObjectMetadata::VolumeMetadata &volume) {
            bool source_seen = false;
            bool image_source = false;
            bool schema_seen = false;
            bool schema_valid = false;
            bool uv_origin_valid = true;
            bool alpha_mode_valid = true;
            bool generator_version_seen = false;
            bool generator_version_valid = true;
            int32_t generator_version = 0;
            bool positive_generator_version = false;
            for (const Metadata &metadata : volume.metadata) {
                if (metadata.key == SURFACE_COLOR_SOURCE_KEY) {
                    source_seen = true;
                    image_source = metadata.value == SURFACE_COLOR_SOURCE_IMAGE_TEXTURE;
                } else if (metadata.key == IMAGE_TEXTURE_SCHEMA_VERSION_KEY) {
                    schema_seen = true;
                    schema_valid = metadata.value == IMAGE_TEXTURE_SCHEMA_VERSION;
                } else if (metadata.key == IMAGE_TEXTURE_UV_ORIGIN_KEY) {
                    SurfaceUvOrigin ignored = SurfaceUvOrigin::BottomLeft;
                    uv_origin_valid = parse_surface_uv_origin(metadata.value, ignored);
                } else if (metadata.key == IMAGE_TEXTURE_ALPHA_MODE_KEY) {
                    RgbaRasterAlphaMode ignored = RgbaRasterAlphaMode::Straight;
                    alpha_mode_valid = parse_raster_alpha_mode(metadata.value, ignored);
                } else if (metadata.key == UV_MAP_GENERATOR_VERSION_KEY) {
                    generator_version_seen = true;
                    generator_version_valid =
                        parse_nonnegative_3mf_integer(metadata.value, generator_version);
                    positive_generator_version =
                        generator_version_valid && generator_version > 0;
                }
            }
            const bool requested = image_source ||
                                   (!source_seen && generator_version_seen && positive_generator_version);
            const bool metadata_valid =
                (!image_source || (schema_seen && schema_valid)) &&
                uv_origin_valid && alpha_mode_valid && generator_version_valid;
            return requested && metadata_valid;
        };

        // Resolve metadata to the exact component resources before touching package
        // image bytes. A third-party appearance texture without CP/Orca path-color
        // metadata is deliberately left compressed and never decoded.
        std::set<Id> requested_objects;
        for (const auto &object_entry : m_objects) {
            const auto metadata_it = m_objects_metadata.find(object_entry.first.second);
            if (metadata_it == m_objects_metadata.end())
                continue;

            std::vector<Component> components;
            _generate_current_object_list(components, object_entry.first, m_current_objects);
            const ObjectMetadata::VolumeMetadataList &volumes = metadata_it->second.volumes;
            for (size_t component_index = 0; component_index < components.size(); ++component_index) {
                const auto object_it = m_current_objects.find(components[component_index].object_id);
                if (object_it == m_current_objects.end())
                    continue;
                const int subobject_id = object_it->second.id;
                const ObjectMetadata::VolumeMetadata *volume = nullptr;
                if (component_index < volumes.size() && volumes[component_index].subobject_id == subobject_id) {
                    volume = &volumes[component_index];
                } else {
                    const auto volume_it = std::find_if(volumes.begin(), volumes.end(), [subobject_id](const auto &candidate) {
                        return candidate.subobject_id == subobject_id;
                    });
                    if (volume_it != volumes.end())
                        volume = &*volume_it;
                }
                if (volume != nullptr && requests_image_texture(*volume))
                    requested_objects.insert(components[component_index].object_id);
            }
        }

        std::set<std::string> paths;
        for (const Id &object_id : requested_objects) {
            const auto object_it = m_current_objects.find(object_id);
            if (object_it == m_current_objects.end())
                continue;
            const Geometry &geometry = object_it->second.geometry;
            if (!geometry.image_texture_file.empty())
                paths.insert(geometry.image_texture_file);
        }

        for (const std::string &path : paths) {
            if (m_decoded_textures.find(path) != m_decoded_textures.end())
                continue;

            ThreeMfDecodedTexture decoded;
            std::vector<uint8_t> encoded;
            decoded.valid = extract_3mf_texture_part(archive, path, encoded, decoded.error) &&
                            decode_3mf_png_texture(encoded, decoded.image, decoded.error);
            if (!decoded.valid)
                add_error("Ignored standard 3MF texture: " + decoded.error);
            m_decoded_textures.emplace(path, std::move(decoded));
        }

        std::set<std::string> raw_paths;
        for (const auto &object_entry : m_objects_metadata) {
            for (const auto &volume : object_entry.second.volumes) {
                bool raw_source = false;
                std::string raw_path;
                for (const Metadata &metadata : volume.metadata) {
                    if (metadata.key == SURFACE_COLOR_SOURCE_KEY)
                        raw_source = metadata.value == SURFACE_COLOR_SOURCE_RAW_ATLAS;
                    else if (metadata.key == RAW_ATLAS_PART_KEY)
                        raw_path = metadata.value;
                }
                if (raw_source && !raw_path.empty())
                    raw_paths.insert(std::move(raw_path));
            }
        }
        for (const std::string &path : raw_paths) {
            std::vector<uint8_t> encoded;
            std::string error;
            RawAtlasInput decoded;
            if (!extract_3mf_texture_part(archive, path, encoded, error) ||
                !decode_projected_raw_atlas(encoded, decoded)) {
                add_error("Ignored invalid raw filament atlas part " + path);
                continue;
            }
            m_decoded_raw_atlases.emplace(path, std::move(decoded));
        }
    }

    void _BBS_3MF_Importer::_generate_current_object_list(std::vector<Component> &sub_objects, Id object_id, IdToCurrentObjectMap &current_objects)
    {
        std::list<std::pair<Component, Transform3d>> id_list;
        id_list.push_back(std::make_pair(Component(object_id, Transform3d::Identity()), Transform3d::Identity()));

        while (!id_list.empty())
        {
            auto current_item = id_list.front();
            Component current_id = current_item.first;
            id_list.pop_front();
            IdToCurrentObjectMap::iterator current_object = current_objects.find(current_id.object_id);
            if (current_object != current_objects.end()) {
                //found one
                if (!current_object->second.components.empty()) {
                    for (const Component &comp : current_object->second.components) {
                        id_list.push_back(std::pair(comp, current_item.second * comp.transform));
                    }
                }
                else if (!(current_object->second.geometry.empty())) {
                    //CurrentObject* ptr = &(current_objects[current_id]);
                    //CurrentObject* ptr2 = &(current_object->second);
                    sub_objects.push_back({ current_object->first, current_item.second});
                }
            }
        }
    }

    bool _BBS_3MF_Importer::_generate_volumes_new(ModelObject& object, const std::vector<Component> &sub_objects, const ObjectMetadata::VolumeMetadataList& volumes, ConfigSubstitutionContext& config_substitutions)
    {
        if (!object.volumes.empty()) {
            add_error("object already built with parts");
            return false;
        }

        //unsigned int geo_tri_count = (unsigned int)geometry.triangles.size();
        unsigned int renamed_volumes_count = 0;

        for (unsigned int index = 0; index < sub_objects.size(); index++)
        {
            //find the volume metadata firstly
            Component sub_comp = sub_objects[index];
            Id object_id = sub_comp.object_id;
            IdToCurrentObjectMap::iterator current_object = m_current_objects.find(object_id);
            if (current_object == m_current_objects.end()) {
                add_error("sub_objects can not be found, id=" + std::to_string(object_id.second));
                return false;
            }
            CurrentObject* sub_object = &(current_object->second);

            const ObjectMetadata::VolumeMetadata* volume_data = nullptr;
            ObjectMetadata::VolumeMetadata default_volume_data(sub_object->id);
            if (index < volumes.size() && volumes[index].subobject_id == sub_object->id)
                volume_data = &volumes[index];
            else for (const ObjectMetadata::VolumeMetadata& volume_iter : volumes) {
                if (volume_iter.subobject_id == sub_object->id) {
                    volume_data = &volume_iter;
                    break;
                }
            }

            bool image_source_marker = false;
            bool raw_atlas_requested = false;
            std::string raw_atlas_part;
            bool surface_color_source_seen = false;
            bool image_schema_seen = false;
            bool image_schema_valid = false;
            bool uv_origin_valid = true;
            bool alpha_mode_seen = false;
            bool alpha_mode_valid = true;
            bool generator_version_seen = false;
            bool generator_version_valid = true;
            SurfaceUvOrigin imported_uv_origin = SurfaceUvOrigin::BottomLeft;
            RgbaRasterAlphaMode imported_alpha_mode = RgbaRasterAlphaMode::Straight;
            int32_t imported_generator_version = 0;
            if (volume_data != nullptr) {
                for (const Metadata &metadata : volume_data->metadata) {
                    if (metadata.key == SURFACE_COLOR_SOURCE_KEY) {
                        surface_color_source_seen = true;
                        image_source_marker = metadata.value == SURFACE_COLOR_SOURCE_IMAGE_TEXTURE;
                        raw_atlas_requested = metadata.value == SURFACE_COLOR_SOURCE_RAW_ATLAS;
                    } else if (metadata.key == RAW_ATLAS_PART_KEY) {
                        raw_atlas_part = metadata.value;
                    } else if (metadata.key == IMAGE_TEXTURE_SCHEMA_VERSION_KEY) {
                        image_schema_seen = true;
                        image_schema_valid = metadata.value == IMAGE_TEXTURE_SCHEMA_VERSION;
                    } else if (metadata.key == IMAGE_TEXTURE_UV_ORIGIN_KEY) {
                        uv_origin_valid = parse_surface_uv_origin(metadata.value, imported_uv_origin);
                    } else if (metadata.key == IMAGE_TEXTURE_ALPHA_MODE_KEY) {
                        alpha_mode_seen = true;
                        alpha_mode_valid = parse_raster_alpha_mode(metadata.value, imported_alpha_mode);
                    } else if (metadata.key == UV_MAP_GENERATOR_VERSION_KEY) {
                        generator_version_seen = true;
                        generator_version_valid = parse_nonnegative_3mf_integer(metadata.value, imported_generator_version);
                    }
                }
            }
            // A standard appearance texture is not a CP path-color authority by itself.
            // Activate only an explicitly marked CP payload, or the established Orca
            // ImageMap compatibility marker (a positive UV generator version).
            const bool orca_image_map_marker = !surface_color_source_seen && generator_version_seen &&
                                                 generator_version_valid && imported_generator_version > 0;
            const bool standard_texture_requested = image_source_marker || orca_image_map_marker;
            const bool standard_texture_metadata_valid =
                (!image_source_marker || (image_schema_seen && image_schema_valid)) &&
                uv_origin_valid && alpha_mode_valid && generator_version_valid;

            Transform3d volume_matrix_to_object = Transform3d::Identity();
            bool        has_transform 		    = false;
            int         shared_mesh_id          = object_id.second;
            if (volume_data)
            {
                int found_count = 0;
                // extract the volume transformation from the volume's metadata, if present
                for (const Metadata& metadata : volume_data->metadata) {
                    if (metadata.key == MATRIX_KEY) {
                        volume_matrix_to_object = Slic3r::Geometry::transform3d_from_string(metadata.value);
                        has_transform 			= ! volume_matrix_to_object.isApprox(Transform3d::Identity(), 1e-10);
                        found_count++;
                    }
                    else if (metadata.key == MESH_SHARED_KEY){
                        //add the shared mesh logic
                        shared_mesh_id = ::atoi(metadata.value.c_str());
                        found_count++;
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": line %1%, shared_mesh_id %2%")%__LINE__%shared_mesh_id;
                    }

                    if (found_count >= 2)
                        break;
                }
            }
            else {
                //create a volume_data
                volume_data = &default_volume_data;
            }

            ModelVolume* volume = nullptr;
            ModelVolume *shared_volume = nullptr;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": line %1%, subobject_id %2%, shared_mesh_id %3%")%__LINE__ %sub_object->id %shared_mesh_id;
            if (shared_mesh_id != -1) {
                std::map<int, ModelVolume*>::iterator iter = m_shared_meshes.find(shared_mesh_id);
                if (iter != m_shared_meshes.end()) {
                    shared_volume = iter->second;
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": line %1%, found shared mesh, id %2%, mesh %3%")%__LINE__%shared_mesh_id%shared_volume;
                }
            }
            else {
                //for some cases, object point to this shared mesh already loaded, treat that one as the root
                std::map<int, ModelVolume*>::iterator iter = m_shared_meshes.find(sub_object->id);
                if (iter != m_shared_meshes.end()) {
                    shared_volume = iter->second;
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": line %1%, already loaded copy-share mesh before, id %2%, mesh %3%")%__LINE__%sub_object->id%shared_volume;
                }
            }

            const size_t triangles_count = sub_object->geometry.triangles.size();
            if (triangles_count == 0) {
                add_error("found no trianges in the object " + std::to_string(sub_object->id));
                return false;
            }
            if (!shared_volume){
                // splits volume out of imported geometry
                indexed_triangle_set its;
                its.indices.assign(sub_object->geometry.triangles.begin(), sub_object->geometry.triangles.end());
                //const size_t triangles_count = its.indices.size();
                //if (triangles_count == 0) {
                //    add_error("found no trianges in the object " + std::to_string(sub_object->id));
                //    return false;
                //}
                for (const Vec3i32& face : its.indices) {
                    for (const int tri_id : face) {
                        if (tri_id < 0 || tri_id >= int(sub_object->geometry.vertices.size())) {
                            add_error("invalid vertex id in object " + std::to_string(sub_object->id));
                            return false;
                        }
                    }
                }

                its.vertices.assign(sub_object->geometry.vertices.begin(), sub_object->geometry.vertices.end());

                // BBS: Allocate dense mesh properties only when the file actually contains one.
                if (!sub_object->geometry.face_properties.empty()) {
                    its.properties.resize(triangles_count);
                    for (const Geometry::TriangleAttribute& attribute : sub_object->geometry.face_properties) {
                        assert(attribute.triangle_id < triangles_count);
                        its.properties[attribute.triangle_id].from_string(attribute.value);
                    }
                }

                TriangleMesh triangle_mesh(std::move(its), volume_data->mesh_stats);

                // BBS: no need to multiply the instance matrix into the volume
                //if (!m_is_bbl_3mf) {
                //    // if the 3mf was not produced by BambuStudio and there is only one instance,
                //    // bake the transformation into the geometry to allow the reload from disk command
                //    // to work properly
                //    if (object.instances.size() == 1) {
                //        triangle_mesh.transform(object.instances.front()->get_transformation().get_matrix(), false);
                //        object.instances.front()->set_transformation(Slic3r::Geometry::Transformation());
                //        //FIXME do the mesh fixing?
                //    }
                //}
                if (triangle_mesh.volume() < 0)
                    triangle_mesh.flip_triangles();

                volume = object.add_volume(std::move(triangle_mesh), ModelVolumeType::MODEL_PART, true, false);
                
                // BBS: Pass UUID from 3MF to ModelVolume
                volume->uuid = sub_object->uuid;
                
                // BBS: Pass 3dmodel.model object id to ModelVolume (for analytics reporting)
                volume->from_loaded_id = sub_object->id;
                
                // BBS: Debug log for UUID verification
                BOOST_LOG_TRIVIAL(warning) << "[UUID-Debug] ModelVolume created: object_uuid=" << object.uuid << ", volume_uuid=" << volume->uuid << ", from_loaded_id=" << volume->from_loaded_id;

                if (shared_mesh_id != -1)
                    //for some cases the shared mesh is in other plate and not loaded in cli slicing
                    //we need to use the first one in the same plate instead
                    m_shared_meshes[shared_mesh_id] = volume;
                else
                    m_shared_meshes[sub_object->id] = volume;
            }
            else {
                //create volume to use shared mesh
                volume = object.add_volume_with_shared_mesh(*shared_volume, ModelVolumeType::MODEL_PART, false);
                // BBS: Pass UUID and from_loaded_id for shared mesh volume too
                volume->uuid = sub_object->uuid;
                volume->from_loaded_id = sub_object->id;
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": line %1%, create volume using shared_mesh %2%")%__LINE__%shared_volume;
            }
            if (!m_is_bbl_3mf && sub_object->geometry.triangle_colors.size() == triangles_count) {
                VolumeColorBinding binding;
                binding.group_id = sub_object->pid;
                binding.color_index = sub_object->pindex;
                binding.triangles = sub_object->geometry.triangle_colors;
                const auto &loaded_faces = volume->mesh().its.indices;
                if (loaded_faces.size() == binding.triangles.size()) {
                    for (size_t face_index = 0; face_index < loaded_faces.size(); ++face_index) {
                        const auto &source = sub_object->geometry.triangles[face_index];
                        const auto &loaded = loaded_faces[face_index];
                        if (source[0] == loaded[0] && source[1] == loaded[2] && source[2] == loaded[1])
                            std::swap(binding.triangles[face_index].indices[1], binding.triangles[face_index].indices[2]);
                    }
                }
                m_volume_color_data[volume->id().id] = std::move(binding);
            }
            // stores the volume matrix taken from the metadata, if present
            if (has_transform)
                volume->source.transform = Slic3r::Geometry::Transformation(volume_matrix_to_object);

            //set transform from 3mf
            Slic3r::Geometry::Transformation comp_transformatino(sub_comp.transform);
            volume->set_transformation(comp_transformatino * volume->get_transformation());
            if (shared_volume) {
                const TriangleMesh& trangle_mesh = volume->mesh();
                Vec3d shift = trangle_mesh.get_init_shift();
                if (!shift.isApprox(Vec3d::Zero()))
                    volume->translate(shift);
            }

            // Reuse annotations together with a shared mesh. They are indexed by the same triangles.
            {
                if (shared_volume != nullptr) {
                    // A new annotation may initially have the same timestamp as the source.
                    // Touching it prevents assign() from treating the copy as a no-op.
                    volume->supported_facets.touch();
                    volume->seam_facets.touch();
                    volume->mmu_segmentation_facets.touch();
                    volume->surface_color_data.touch();
                    volume->fuzzy_skin_facets.touch();
                    volume->supported_facets.assign(shared_volume->supported_facets);
                    volume->seam_facets.assign(shared_volume->seam_facets);
                    volume->mmu_segmentation_facets.assign(shared_volume->mmu_segmentation_facets);
                    volume->surface_color_data.assign(shared_volume->surface_color_data);
                    volume->fuzzy_skin_facets.assign(shared_volume->fuzzy_skin_facets);
                } else {
                    volume->supported_facets.reserve(sub_object->geometry.custom_supports.size());
                    volume->seam_facets.reserve(sub_object->geometry.custom_seam.size());
                    volume->mmu_segmentation_facets.reserve(sub_object->geometry.mmu_segmentation.size());
                    volume->fuzzy_skin_facets.reserve(sub_object->geometry.fuzzy_skin.size());
                    for (const Geometry::TriangleAttribute& attribute : sub_object->geometry.custom_supports) {
                        volume->supported_facets.set_triangle_from_string(attribute.triangle_id, attribute.value);
                    }
                    for (const Geometry::TriangleAttribute& attribute : sub_object->geometry.custom_seam) {
                        volume->seam_facets.set_triangle_from_string(attribute.triangle_id, attribute.value);
                    }
                    for (const Geometry::TriangleAttribute& attribute : sub_object->geometry.mmu_segmentation) {
                        volume->mmu_segmentation_facets.set_triangle_from_string(attribute.triangle_id, attribute.value);
                    }
                    for (const Geometry::TriangleAttribute& attribute : sub_object->geometry.fuzzy_skin) {
                        volume->fuzzy_skin_facets.set_triangle_from_string(attribute.triangle_id, attribute.value);
                    }

                    // Parse every ImageMap facet into a temporary payload first. A malformed
                    // attribute invalidates the complete payload and never mutates the volume.
                    if (!standard_texture_requested && !sub_object->geometry.texture_mapping_color.empty()) {
                        std::vector<RgbaFacets3mfTriangleView> encoded_facets;
                        encoded_facets.reserve(sub_object->geometry.texture_mapping_color.size());
                        bool valid_facets = true;
                        for (const Geometry::TriangleAttribute &attribute : sub_object->geometry.texture_mapping_color) {
                            if (attribute.triangle_id >= triangles_count ||
                                attribute.triangle_id > size_t(std::numeric_limits<int32_t>::max())) {
                                valid_facets = false;
                                break;
                            }
                            encoded_facets.push_back({int32_t(attribute.triangle_id), attribute.value});
                        }

                        RgbaFacetsData imported_facets;
                        if (valid_facets)
                            valid_facets = decode_rgba_facets_3mf(encoded_facets, imported_facets);
                        if (valid_facets) {
                            valid_facets = volume->surface_color_data.replace_rgba_facets(
                                std::move(imported_facets), volume->mesh().its);
                        }
                        if (!valid_facets) {
                            add_error("Ignored invalid texture_mapping_color facet payload in object " +
                                      std::to_string(sub_object->id));
                        }
                    }
                    volume->supported_facets.shrink_to_fit();
                    volume->seam_facets.shrink_to_fit();
                    volume->mmu_segmentation_facets.shrink_to_fit();
                    volume->mmu_segmentation_facets.touch();
                    volume->fuzzy_skin_facets.shrink_to_fit();
                    volume->fuzzy_skin_facets.touch();
                }
            }

            if (standard_texture_requested) {
                // Never inherit or fall back to another surface-color authority when
                // an explicitly marked ImageTexture package is incomplete.
                volume->surface_color_data.clear();
                bool valid_texture = standard_texture_metadata_valid &&
                                     !sub_object->geometry.invalid_image_texture &&
                                     sub_object->geometry.image_texture_sampling_set &&
                                     !sub_object->geometry.image_texture_file.empty() &&
                                     sub_object->geometry.image_texture_uvs.size() == triangles_count;

                const auto decoded_it = m_decoded_textures.find(sub_object->geometry.image_texture_file);
                valid_texture = valid_texture && decoded_it != m_decoded_textures.end() && decoded_it->second.valid;

                ImageTextureData imported_texture;
                if (valid_texture) {
                    imported_texture.image = decoded_it->second.image;
                    if (alpha_mode_seen)
                        imported_texture.image.alpha_mode = imported_alpha_mode;
                    imported_texture.sampling = sub_object->geometry.image_texture_sampling;
                    imported_texture.sampling.uv_origin = imported_uv_origin;
                    imported_texture.uv_map_generator_version = imported_generator_version;
                    imported_texture.triangle_uvs = sub_object->geometry.image_texture_uvs;
                    if (imported_uv_origin == SurfaceUvOrigin::TopLeft) {
                        // 3MF texture coordinates use a bottom-left origin. Restore
                        // CP's explicit top-left convention without touching PNG rows.
                        for (SurfaceTriangleUv &triangle_uv : imported_texture.triangle_uvs) {
                            if (triangle_uv.valid == 0)
                                continue;
                            for (Vec2f &uv : triangle_uv.uv)
                                uv.y() = 1.f - uv.y();
                        }
                    }

                    const auto &mesh_indices = volume->mesh().its.indices;
                    valid_texture = mesh_indices.size() == sub_object->geometry.triangles.size();
                    for (size_t triangle_idx = 0; valid_texture && triangle_idx < mesh_indices.size(); ++triangle_idx) {
                        const Vec3i32 &source = sub_object->geometry.triangles[triangle_idx];
                        const Vec3i32 &stored = mesh_indices[triangle_idx];
                        const bool same = stored[0] == source[0] && stored[1] == source[1] && stored[2] == source[2];
                        const bool flipped = stored[0] == source[0] && stored[1] == source[2] && stored[2] == source[1];
                        if (!same && !flipped) {
                            valid_texture = false;
                            break;
                        }

                        SurfaceTriangleUv &uv = imported_texture.triangle_uvs[triangle_idx];
                        if (flipped)
                            std::swap(uv.uv[1], uv.uv[2]);
                        // A winding repair changes the corner order but not the face.
                        // Keep the texture coordinates attached to their vertices.
                    }
                }

                if (valid_texture)
                    valid_texture = volume->surface_color_data.replace_image_texture(
                        std::move(imported_texture), volume->mesh().its);
                if (!valid_texture) {
                    add_error("Ignored incomplete or invalid marked standard 3MF ImageTexture payload in object " +
                              std::to_string(sub_object->id));
                }
            }
            if (raw_atlas_requested) {
                volume->surface_color_data.clear();
                const auto found = m_decoded_raw_atlases.find(raw_atlas_part);
                bool valid_raw = !raw_atlas_part.empty() && found != m_decoded_raw_atlases.end();
                RawAtlasInput raw;
                if (valid_raw) {
                    raw = found->second;
                    const auto &stored_indices = volume->mesh().its.indices;
                    valid_raw = raw.triangle_uvs.size() == stored_indices.size() &&
                                stored_indices.size() == sub_object->geometry.triangles.size();
                    for (size_t triangle_idx = 0; valid_raw && triangle_idx < stored_indices.size(); ++triangle_idx) {
                        const Vec3i32 &source = sub_object->geometry.triangles[triangle_idx];
                        const Vec3i32 &stored = stored_indices[triangle_idx];
                        const bool same = stored[0] == source[0] && stored[1] == source[1] && stored[2] == source[2];
                        const bool flipped = stored[0] == source[0] && stored[1] == source[2] && stored[2] == source[1];
                        if (!same && !flipped) {
                            valid_raw = false;
                            break;
                        }
                        if (flipped)
                            std::swap(raw.triangle_uvs[triangle_idx].uv[1], raw.triangle_uvs[triangle_idx].uv[2]);
                    }
                }
                if (valid_raw)
                    valid_raw = volume->surface_color_data.replace_raw_atlas(std::move(raw), volume->mesh().its);
                if (!valid_raw)
                    add_error("Ignored invalid raw filament atlas in object " + std::to_string(sub_object->id));
            }
            volume->set_type(volume_data->part_type);
            
            if (auto &es = volume_data->shape_configuration; es.has_value())
                volume->emboss_shape = std::move(es);            
            if (auto &tc = volume_data->text_configuration; tc.has_value())
                volume->text_configuration = std::move(tc);

            // apply the remaining volume's metadata
            for (const Metadata& metadata : volume_data->metadata) {
                if (metadata.key == NAME_KEY)
                    volume->name = metadata.value;
                //else if ((metadata.key == MODIFIER_KEY) && (metadata.value == "1"))
				//	volume->set_type(ModelVolumeType::PARAMETER_MODIFIER);
				//for old format
                else if ((metadata.key == VOLUME_TYPE_KEY) || (metadata.key == PART_TYPE_KEY))
                    volume->set_type(ModelVolume::type_from_string(metadata.value));
                else if (metadata.key == SOURCE_FILE_KEY)
                    volume->source.input_file = metadata.value;
                else if (metadata.key == SOURCE_OBJECT_ID_KEY)
                    volume->source.object_idx = ::atoi(metadata.value.c_str());
                else if (metadata.key == SOURCE_VOLUME_ID_KEY)
                    volume->source.volume_idx = ::atoi(metadata.value.c_str());
                else if (metadata.key == SOURCE_OFFSET_X_KEY)
                    volume->source.mesh_offset(0) = ::atof(metadata.value.c_str());
                else if (metadata.key == SOURCE_OFFSET_Y_KEY)
                    volume->source.mesh_offset(1) = ::atof(metadata.value.c_str());
                else if (metadata.key == SOURCE_OFFSET_Z_KEY)
                    volume->source.mesh_offset(2) = ::atof(metadata.value.c_str());
                else if (metadata.key == SOURCE_IN_INCHES)
                    volume->source.is_converted_from_inches = metadata.value == "1";
                else if (metadata.key == SOURCE_IN_METERS)
                    volume->source.is_converted_from_meters = metadata.value == "1";
                else if (metadata.key == PART_GUID_KEY)
                    volume->set_part_guid(metadata.value);
                else if (metadata.key == ASSEMBLY_SRC_GUID_KEY)
                    volume->set_assembly_src_guid(metadata.value);
                else if ((metadata.key == MATRIX_KEY) || (metadata.key == MESH_SHARED_KEY) ||
                         metadata.key == SURFACE_COLOR_SOURCE_KEY ||
                         metadata.key == RAW_ATLAS_PART_KEY ||
                         metadata.key == IMAGE_TEXTURE_SCHEMA_VERSION_KEY ||
                         metadata.key == IMAGE_TEXTURE_UV_ORIGIN_KEY ||
                         metadata.key == IMAGE_TEXTURE_ALPHA_MODE_KEY ||
                         metadata.key == UV_MAP_GENERATOR_VERSION_KEY)
                    continue;
                else
                    load_local_parameter(volume->config, metadata.key, metadata.value, config_substitutions, m_legacy_project);
            }

            // this may happen for 3mf saved by 3rd part softwares
            if (volume->name.empty()) {
                volume->name = object.name;
                if (renamed_volumes_count > 0)
                    volume->name += "_" + std::to_string(renamed_volumes_count + 1);
                ++renamed_volumes_count;
            }
        }

        // Adding each volume separately would serialize an ever-growing object repeatedly.
        Slic3r::save_object_mesh(object);
        return true;
    }
    /*
    bool _BBS_3MF_Importer::_generate_volumes(ModelObject& object, const Geometry& geometry, const ObjectMetadata::VolumeMetadataList& volumes, ConfigSubstitutionContext& config_substitutions)
    {
        if (!object.volumes.empty()) {
            add_error("Found invalid volumes count");
            return false;
        }

        unsigned int geo_tri_count = (unsigned int)geometry.triangles.size();
        unsigned int renamed_volumes_count = 0;

        for (const ObjectMetadata::VolumeMetadata& volume_data : volumes) {
            if (geo_tri_count <= volume_data.first_triangle_id || geo_tri_count <= volume_data.last_triangle_id || volume_data.last_triangle_id < volume_data.first_triangle_id) {
                add_error("Found invalid triangle id");
                return false;
            }

            Transform3d volume_matrix_to_object = Transform3d::Identity();
            bool        has_transform 		    = false;
            // extract the volume transformation from the volume's metadata, if present
            for (const Metadata& metadata : volume_data.metadata) {
                if (metadata.key == MATRIX_KEY) {
                    volume_matrix_to_object = Slic3r::Geometry::transform3d_from_string(metadata.value);
                    has_transform 			= ! volume_matrix_to_object.isApprox(Transform3d::Identity(), 1e-10);
                    break;
                }
            }

            // splits volume out of imported geometry
            indexed_triangle_set its;
            its.indices.assign(geometry.triangles.begin() + volume_data.first_triangle_id, geometry.triangles.begin() + volume_data.last_triangle_id + 1);
            const size_t triangles_count = its.indices.size();
            if (triangles_count == 0) {
                add_error("An empty triangle mesh found");
                return false;
            }

            {
                int min_id = its.indices.front()[0];
                int max_id = min_id;
                for (const Vec3i32& face : its.indices) {
                    for (const int tri_id : face) {
                        if (tri_id < 0 || tri_id >= int(geometry.vertices.size())) {
                            add_error("Found invalid vertex id");
                            return false;
                        }
                        min_id = std::min(min_id, tri_id);
                        max_id = std::max(max_id, tri_id);
                    }
                }
                its.vertices.assign(geometry.vertices.begin() + min_id, geometry.vertices.begin() + max_id + 1);

                // BBS
                for (const std::string prop_str : geometry.face_properties) {
                    FaceProperty face_prop;
                    face_prop.from_string(prop_str);
                    its.properties.push_back(face_prop);
                }

                // rebase indices to the current vertices list
                for (Vec3i32& face : its.indices)
                    for (int& tri_id : face)
                        tri_id -= min_id;
            }

            TriangleMesh triangle_mesh(std::move(its), volume_data.mesh_stats);

            if (!m_is_bbl_3mf) {
                // if the 3mf was not produced by CrealityPrint and there is only one instance,
                // bake the transformation into the geometry to allow the reload from disk command
                // to work properly
                if (object.instances.size() == 1) {
                    triangle_mesh.transform(object.instances.front()->get_transformation().get_matrix(), false);
                    object.instances.front()->set_transformation(Slic3r::Geometry::Transformation());
                    //FIXME do the mesh fixing?
                }
            }
            if (triangle_mesh.volume() < 0)
                triangle_mesh.flip_triangles();

			ModelVolume* volume = object.add_volume(std::move(triangle_mesh));
            // stores the volume matrix taken from the metadata, if present
            if (has_transform)
                volume->source.transform = Slic3r::Geometry::Transformation(volume_matrix_to_object);
            volume->calculate_convex_hull();

            // recreate custom supports, seam and mmu segmentation from previously loaded attribute
            volume->supported_facets.reserve(triangles_count);
            volume->seam_facets.reserve(triangles_count);
            volume->mmu_segmentation_facets.reserve(triangles_count);
            for (size_t i=0; i<triangles_count; ++i) {
                size_t index = volume_data.first_triangle_id + i;
                assert(index < geometry.custom_supports.size());
                assert(index < geometry.custom_seam.size());
                assert(index < geometry.mmu_segmentation.size());
                if (! geometry.custom_supports[index].empty())
                    volume->supported_facets.set_triangle_from_string(i, geometry.custom_supports[index]);
                if (! geometry.custom_seam[index].empty())
                    volume->seam_facets.set_triangle_from_string(i, geometry.custom_seam[index]);
                if (! geometry.mmu_segmentation[index].empty())
                    volume->mmu_segmentation_facets.set_triangle_from_string(i, geometry.mmu_segmentation[index]);
            }
            volume->supported_facets.shrink_to_fit();
            volume->seam_facets.shrink_to_fit();
            volume->mmu_segmentation_facets.shrink_to_fit();

            volume->set_type(volume_data.part_type);

            // apply the remaining volume's metadata
            for (const Metadata& metadata : volume_data.metadata) {
                if (metadata.key == NAME_KEY)
                    volume->name = metadata.value;
                //else if ((metadata.key == MODIFIER_KEY) && (metadata.value == "1"))
				//	volume->set_type(ModelVolumeType::PARAMETER_MODIFIER);
				//for old format
                else if ((metadata.key == VOLUME_TYPE_KEY) || (metadata.key == PART_TYPE_KEY))
                    volume->set_type(ModelVolume::type_from_string(metadata.value));
                else if (metadata.key == SOURCE_FILE_KEY)
                    volume->source.input_file = metadata.value;
                else if (metadata.key == SOURCE_OBJECT_ID_KEY)
                    volume->source.object_idx = ::atoi(metadata.value.c_str());
                else if (metadata.key == SOURCE_VOLUME_ID_KEY)
                    volume->source.volume_idx = ::atoi(metadata.value.c_str());
                else if (metadata.key == SOURCE_OFFSET_X_KEY)
                    volume->source.mesh_offset(0) = ::atof(metadata.value.c_str());
                else if (metadata.key == SOURCE_OFFSET_Y_KEY)
                    volume->source.mesh_offset(1) = ::atof(metadata.value.c_str());
                else if (metadata.key == SOURCE_OFFSET_Z_KEY)
                    volume->source.mesh_offset(2) = ::atof(metadata.value.c_str());
                else if (metadata.key == SOURCE_IN_INCHES)
                    volume->source.is_converted_from_inches = metadata.value == "1";
                else if (metadata.key == SOURCE_IN_METERS)
                    volume->source.is_converted_from_meters = metadata.value == "1";
                else if (metadata.key == PART_GUID_KEY)
                    volume->set_part_guid(metadata.value);
                else if (metadata.key == ASSEMBLY_SRC_GUID_KEY)
                    volume->set_assembly_src_guid(metadata.value);
                else
                    load_local_parameter(volume->config, metadata.key, metadata.value, config_substitutions, m_legacy_project);
            }

            // this may happen for 3mf saved by 3rd part softwares
            if (volume->name.empty()) {
                volume->name = object.name;
                if (renamed_volumes_count > 0)
                    volume->name += "_" + std::to_string(renamed_volumes_count + 1);
                ++renamed_volumes_count;
            }
        }

        return true;
    }
    */
    void XMLCALL _BBS_3MF_Importer::_handle_start_model_xml_element(void* userData, const char* name, const char** attributes)
    {
        _BBS_3MF_Importer* importer = (_BBS_3MF_Importer*)userData;
        if (importer != nullptr)
            importer->_handle_start_model_xml_element(name, attributes);
    }

    void XMLCALL _BBS_3MF_Importer::_handle_end_model_xml_element(void* userData, const char* name)
    {
        _BBS_3MF_Importer* importer = (_BBS_3MF_Importer*)userData;
        if (importer != nullptr)
            importer->_handle_end_model_xml_element(name);
    }

    void XMLCALL _BBS_3MF_Importer::_handle_xml_characters(void* userData, const XML_Char* s, int len)
    {
        _BBS_3MF_Importer* importer = (_BBS_3MF_Importer*)userData;
        if (importer != nullptr)
            importer->_handle_xml_characters(s, len);
    }

    void XMLCALL _BBS_3MF_Importer::_handle_start_config_xml_element(void* userData, const char* name, const char** attributes)
    {
        _BBS_3MF_Importer* importer = (_BBS_3MF_Importer*)userData;
        if (importer != nullptr)
            importer->_handle_start_config_xml_element(name, attributes);
    }

    void XMLCALL _BBS_3MF_Importer::_handle_end_config_xml_element(void* userData, const char* name)
    {
        _BBS_3MF_Importer* importer = (_BBS_3MF_Importer*)userData;
        if (importer != nullptr)
            importer->_handle_end_config_xml_element(name);
    }


    /* functions of ObjectImporter */
    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_model(const char** attributes, unsigned int num_attributes)
    {
        object_unit_factor = bbs_get_unit_factor(bbs_get_attribute_value_string(attributes, num_attributes, UNIT_ATTR));

        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_model()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_resources(const char** attributes, unsigned int num_attributes)
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_resources()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_object(const char** attributes, unsigned int num_attributes)
    {
        // reset current object data
        if (current_object) {
            delete current_object;
            current_object = nullptr;
        }

        std::string object_type = bbs_get_attribute_value_string(attributes, num_attributes, TYPE_ATTR);

        if (bbs_is_valid_object_type(object_type)) {
            if (!current_object) {
                current_object = new CurrentObject();
            }

            current_object->id = bbs_get_attribute_value_int(attributes, num_attributes, ID_ATTR);
            current_object->name = bbs_get_attribute_value_string(attributes, num_attributes, NAME_ATTR);

            current_object->uuid = bbs_get_attribute_value_string(attributes, num_attributes, PUUID_ATTR);
            if (current_object->uuid.empty()) {
                current_object->uuid = bbs_get_attribute_value_string(attributes, num_attributes, PUUID_LOWER_ATTR);
            }
            current_object->pid = bbs_get_attribute_value_charptr(attributes, num_attributes, PID_ATTR) != nullptr
                ? bbs_get_attribute_value_int(attributes, num_attributes, PID_ATTR) : -1;
            current_object->pindex = bbs_get_attribute_value_charptr(attributes, num_attributes, PINDEX_ATTR) != nullptr
                ? bbs_get_attribute_value_int(attributes, num_attributes, PINDEX_ATTR) : 0;
        }

        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_object()
    {
        if (!current_object || (current_object->id == -1)) {
            top_importer->add_error("Found invalid object for "+ object_path);
            return false;
        }
        else {
            if (is_bbl_3mf && boost::ends_with(current_object->uuid, OBJECT_UUID_SUFFIX) && top_importer->m_load_restore) {
                std::istringstream iss(current_object->uuid);
                int backup_id;
                bool need_replace = false;
                if (iss >> std::hex >> backup_id) {
                    need_replace = (current_object->id != backup_id);
                    current_object->id = backup_id;
                }
                //if (need_replace)
                {
                    for (int index = 0; index < current_object->components.size(); index++)
                    {
                        int temp_id = (index + 1) << 16 | backup_id;
                        Component& component = current_object->components[index];
                        std::string new_path = component.object_id.first;
                        Id new_id = std::make_pair(new_path, temp_id);
                        IdToCurrentObjectMap::iterator object_it = object_list.find(component.object_id);
                        if (object_it != object_list.end()) {
                            CurrentObject new_object;
                            new_object.geometry = std::move(object_it->second.geometry);
                            new_object.id = temp_id;
                            new_object.model_object_idx = object_it->second.model_object_idx;
                            new_object.name = object_it->second.name;
                            new_object.uuid = object_it->second.uuid;

                            object_list.erase(object_it);
                            object_list.insert({ new_id, std::move(new_object) });
                        }
                        else {
                            top_importer->add_error("can not find object for component, id=" + std::to_string(component.object_id.second));
                            delete current_object;
                            current_object = nullptr;
                            return false;
                        }

                        component.object_id.second = temp_id;
                    }
                }
            }
            Id id = std::make_pair(object_path, current_object->id);
            if (object_list.find(id) == object_list.end()) {
                object_list.insert({ id, std::move(*current_object) });
                delete current_object;
                current_object = nullptr;
            }
            else {
                top_importer->add_error("Found object with duplicate id for "+object_path);
                delete current_object;
                current_object = nullptr;
                return false;
            }
        }

        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_color_group(const char **attributes, unsigned int num_attributes)
    {
        object_current_color_group = bbs_get_attribute_value_int(attributes, num_attributes, ID_ATTR);
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_color_group()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_color(const char **attributes, unsigned int num_attributes)
    {
        std::string color = bbs_get_attribute_value_string(attributes, num_attributes, COLOR_ATTR);
        object_group_id_to_color[object_current_color_group].push_back(color);
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_color()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_texture_2d(const char **attributes, unsigned int num_attributes)
    {
        int id = -1;
        if (!parse_3mf_int_attribute(attributes, num_attributes, ID_ATTR, id) || id <= 0)
            return true;

        ThreeMfTexture2DResource resource;
        resource.content_type = bbs_get_attribute_value_string(attributes, num_attributes, CONTENTTYPE_ATTR);
        resource.sampling.address_u = SurfaceTextureAddressMode::Repeat;
        resource.sampling.address_v = SurfaceTextureAddressMode::Repeat;
        resource.sampling.filter = SurfaceTextureFilterMode::Bilinear;
        resource.sampling.uv_origin = SurfaceUvOrigin::BottomLeft;

        const std::string raw_path = xml_unescape(bbs_get_attribute_value_string(attributes, num_attributes, PATH_ATTR));
        const bool path_valid = safe_3mf_texture_part_path(raw_path, resource.path);
        const bool content_valid = resource.content_type.empty() ?
            boost::algorithm::iends_with(resource.path, ".png") :
            boost::algorithm::iequals(resource.content_type, "image/png");
        resource.valid = path_valid && content_valid &&
            parse_3mf_texture_address_mode(bbs_get_attribute_value_string(attributes, num_attributes, TILESTYLEU_ATTR), resource.sampling.address_u) &&
            parse_3mf_texture_address_mode(bbs_get_attribute_value_string(attributes, num_attributes, TILESTYLEV_ATTR), resource.sampling.address_v) &&
            parse_3mf_texture_filter_mode(bbs_get_attribute_value_string(attributes, num_attributes, FILTER_ATTR), resource.sampling.filter);

        const auto inserted = object_texture_resources.emplace(id, std::move(resource));
        if (!inserted.second)
            inserted.first->second.valid = false;
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_texture_2d()
    {
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_texture_2d_group(const char **attributes, unsigned int num_attributes)
    {
        int id = -1;
        int tex_id = -1;
        if (!parse_3mf_int_attribute(attributes, num_attributes, ID_ATTR, id) || id <= 0 ||
            !parse_3mf_int_attribute(attributes, num_attributes, TEXID_ATTR, tex_id) || tex_id <= 0) {
            object_current_texture_group = -1;
            return true;
        }

        ThreeMfTexture2DGroupResource group;
        group.tex_id = tex_id;
        const auto inserted = object_texture_groups.emplace(id, std::move(group));
        object_current_texture_group = id;
        if (!inserted.second)
            inserted.first->second.valid = false;
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_texture_2d_group()
    {
        object_current_texture_group = -1;
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_tex2coord(const char **attributes, unsigned int num_attributes)
    {
        const auto group_it = object_texture_groups.find(object_current_texture_group);
        if (group_it == object_texture_groups.end())
            return true;

        float u = 0.f;
        float v = 0.f;
        if (!parse_3mf_float_attribute(attributes, num_attributes, U_ATTR, u) ||
            !parse_3mf_float_attribute(attributes, num_attributes, V_ATTR, v)) {
            group_it->second.valid = false;
            return true;
        }
        group_it->second.coords.emplace_back(u, v);
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_tex2coord()
    {
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_mesh(const char** attributes, unsigned int num_attributes)
    {
        // reset current geometry
        if (current_object)
            current_object->geometry.reset();
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_mesh()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_vertices(const char** attributes, unsigned int num_attributes)
    {
        // reset current vertices
        if (current_object)
            current_object->geometry.vertices.clear();
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_vertices()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_vertex(const char** attributes, unsigned int num_attributes)
    {
        // appends the vertex coordinates
        // missing values are set equal to ZERO
        if (current_object)
            current_object->geometry.vertices.emplace_back(
                object_unit_factor * bbs_get_attribute_value_float(attributes, num_attributes, X_ATTR),
                object_unit_factor * bbs_get_attribute_value_float(attributes, num_attributes, Y_ATTR),
                object_unit_factor * bbs_get_attribute_value_float(attributes, num_attributes, Z_ATTR));
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_vertex()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_triangles(const char** attributes, unsigned int num_attributes)
    {
        // reset current triangles
        if (current_object) {
            current_object->geometry.triangles.clear();
            current_object->geometry.triangle_colors.clear();
        }
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_triangles()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_triangle(const char** attributes, unsigned int num_attributes)
    {
        // we are ignoring the following attributes:
        // p1
        // p2
        // p3
        // pid
        // see specifications

        // appends the triangle's vertices indices
        // missing values are set equal to ZERO
        if (current_object) {
            current_object->geometry.triangles.emplace_back(
                bbs_get_attribute_value_int(attributes, num_attributes, V1_ATTR),
                bbs_get_attribute_value_int(attributes, num_attributes, V2_ATTR),
                bbs_get_attribute_value_int(attributes, num_attributes, V3_ATTR));

            current_object->geometry.append_triangle_attributes(
                current_object->geometry.triangles.size() - 1, attributes, num_attributes);

            if (!is_bbl_3mf) {
                TriangleColorBinding binding;
                binding.group_id = bbs_get_attribute_value_charptr(attributes, num_attributes, PID_ATTR) != nullptr
                    ? bbs_get_attribute_value_int(attributes, num_attributes, PID_ATTR) : current_object->pid;
                if (binding.group_id >= 0) {
                    binding.indices[0] = bbs_get_attribute_value_charptr(attributes, num_attributes, P1_ATTR) != nullptr
                        ? bbs_get_attribute_value_int(attributes, num_attributes, P1_ATTR) : current_object->pindex;
                    binding.indices[1] = bbs_get_attribute_value_charptr(attributes, num_attributes, P2_ATTR) != nullptr
                        ? bbs_get_attribute_value_int(attributes, num_attributes, P2_ATTR) : binding.indices[0];
                    binding.indices[2] = bbs_get_attribute_value_charptr(attributes, num_attributes, P3_ATTR) != nullptr
                        ? bbs_get_attribute_value_int(attributes, num_attributes, P3_ATTR) : binding.indices[0];
                }
                auto &colors = current_object->geometry.triangle_colors;
                if (binding.group_id >= 0 && colors.empty() && current_object->geometry.triangles.size() > 1)
                    colors.resize(current_object->geometry.triangles.size() - 1);
                if (binding.group_id >= 0 || !colors.empty())
                    colors.push_back(binding);
            }
            if (!object_texture_groups.empty() || !current_object->geometry.image_texture_uvs.empty()) {
                current_object->geometry.append_triangle_texture(
                    object_texture_groups, object_texture_resources,
                    current_object->geometry.triangles.size() - 1, attributes, num_attributes);
            }
        }
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_triangle()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_components(const char** attributes, unsigned int num_attributes)
    {
        // reset current components
        if (current_object)
            current_object->components.clear();
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_components()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_component(const char** attributes, unsigned int num_attributes)
    {
        int object_id = bbs_get_attribute_value_int(attributes, num_attributes, OBJECTID_ATTR);
        Transform3d transform = bbs_get_transform_from_3mf_specs_string(bbs_get_attribute_value_string(attributes, num_attributes, TRANSFORM_ATTR));

        /*Id id = std::make_pair(m_sub_model_path, object_id);
        IdToModelObjectMap::iterator object_item = m_objects.find(id);
        if (object_item == m_objects.end()) {
            IdToAliasesMap::iterator alias_item = m_objects_aliases.find(id);
            if (alias_item == m_objects_aliases.end()) {
                add_error("Found component with invalid object id");
                return false;
            }
        }*/

        if (current_object) {
            Id id = std::make_pair(object_path, object_id);
            current_object->components.emplace_back(id, transform);
        }

        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_component()
    {
        // do nothing
        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_start_metadata(const char** attributes, unsigned int num_attributes)
    {
        obj_curr_metadata_name.clear();

        std::string name = bbs_get_attribute_value_string(attributes, num_attributes, NAME_ATTR);
        if (!name.empty()) {
            obj_curr_metadata_name = name;
        }

        return true;
    }

    bool _BBS_3MF_Importer::ObjectImporter::_handle_object_end_metadata()
    {
        if ((obj_curr_metadata_name == BBS_3MF_VERSION)||(obj_curr_metadata_name == BBS_3MF_VERSION1)) {
            is_bbl_3mf = true;
        }
        return true;
    }
    void _BBS_3MF_Importer::ObjectImporter::_handle_object_start_model_xml_element(const char* name, const char** attributes)
    {
        if (object_xml_parser == nullptr)
            return;

        bool res = true;
        unsigned int num_attributes = (unsigned int)XML_GetSpecifiedAttributeCount(object_xml_parser);
        if (::strcmp(MODEL_TAG, name) == 0)
            object_material_prefixes = material_prefixes(attributes, num_attributes);

        if (::strcmp(MODEL_TAG, name) == 0)
            res = _handle_object_start_model(attributes, num_attributes);
        else if (::strcmp(RESOURCES_TAG, name) == 0)
            res = _handle_object_start_resources(attributes, num_attributes);
        else if (::strcmp(OBJECT_TAG, name) == 0)
            res = _handle_object_start_object(attributes, num_attributes);
        else if (is_material_element(name, object_material_prefixes, "colorgroup"))
            res = _handle_object_start_color_group(attributes, num_attributes);
        else if (is_material_element(name, object_material_prefixes, "color"))
            res = _handle_object_start_color(attributes, num_attributes);
        else if (::strcmp(TEXTURE_2D_TAG, name) == 0)
            res = _handle_object_start_texture_2d(attributes, num_attributes);
        else if (::strcmp(TEXTURE_2D_GROUP_TAG, name) == 0)
            res = _handle_object_start_texture_2d_group(attributes, num_attributes);
        else if (::strcmp(TEX2COORD_TAG, name) == 0)
            res = _handle_object_start_tex2coord(attributes, num_attributes);
        else if (::strcmp(MESH_TAG, name) == 0)
            res = _handle_object_start_mesh(attributes, num_attributes);
        else if (::strcmp(VERTICES_TAG, name) == 0)
            res = _handle_object_start_vertices(attributes, num_attributes);
        else if (::strcmp(VERTEX_TAG, name) == 0)
            res = _handle_object_start_vertex(attributes, num_attributes);
        else if (::strcmp(TRIANGLES_TAG, name) == 0)
            res = _handle_object_start_triangles(attributes, num_attributes);
        else if (::strcmp(TRIANGLE_TAG, name) == 0)
            res = _handle_object_start_triangle(attributes, num_attributes);
        else if (::strcmp(COMPONENTS_TAG, name) == 0)
            res = _handle_object_start_components(attributes, num_attributes);
        else if (::strcmp(COMPONENT_TAG, name) == 0)
            res = _handle_object_start_component(attributes, num_attributes);
        else if (::strcmp(METADATA_TAG, name) == 0)
            res = _handle_object_start_metadata(attributes, num_attributes);

        if (!res)
            _stop_object_xml_parser();
    }

    void _BBS_3MF_Importer::ObjectImporter::_handle_object_end_model_xml_element(const char* name)
    {
        if (object_xml_parser == nullptr)
            return;

        bool res = true;

        if (::strcmp(MODEL_TAG, name) == 0)
            res = _handle_object_end_model();
        else if (::strcmp(RESOURCES_TAG, name) == 0)
            res = _handle_object_end_resources();
        else if (::strcmp(OBJECT_TAG, name) == 0)
            res = _handle_object_end_object();
        else if (is_material_element(name, object_material_prefixes, "colorgroup"))
            res = _handle_object_end_color_group();
        else if (is_material_element(name, object_material_prefixes, "color"))
            res = _handle_object_end_color();
        else if (::strcmp(TEXTURE_2D_TAG, name) == 0)
            res = _handle_object_end_texture_2d();
        else if (::strcmp(TEXTURE_2D_GROUP_TAG, name) == 0)
            res = _handle_object_end_texture_2d_group();
        else if (::strcmp(TEX2COORD_TAG, name) == 0)
            res = _handle_object_end_tex2coord();
        else if (::strcmp(MESH_TAG, name) == 0)
            res = _handle_object_end_mesh();
        else if (::strcmp(VERTICES_TAG, name) == 0)
            res = _handle_object_end_vertices();
        else if (::strcmp(VERTEX_TAG, name) == 0)
            res = _handle_object_end_vertex();
        else if (::strcmp(TRIANGLES_TAG, name) == 0)
            res = _handle_object_end_triangles();
        else if (::strcmp(TRIANGLE_TAG, name) == 0)
            res = _handle_object_end_triangle();
        else if (::strcmp(COMPONENTS_TAG, name) == 0)
            res = _handle_object_end_components();
        else if (::strcmp(COMPONENT_TAG, name) == 0)
            res = _handle_object_end_component();
        else if (::strcmp(METADATA_TAG, name) == 0)
            res = _handle_object_end_metadata();

        if (!res)
            _stop_object_xml_parser();
    }

    void _BBS_3MF_Importer::ObjectImporter::_handle_object_xml_characters(const XML_Char* s, int len)
    {
        obj_curr_characters.append(s, len);
    }

    void XMLCALL _BBS_3MF_Importer::ObjectImporter::_handle_object_start_model_xml_element(void* userData, const char* name, const char** attributes)
    {
        ObjectImporter* importer = (ObjectImporter*)userData;
        if (importer != nullptr)
            importer->_handle_object_start_model_xml_element(name, attributes);
    }

    void XMLCALL _BBS_3MF_Importer::ObjectImporter::_handle_object_end_model_xml_element(void* userData, const char* name)
    {
        ObjectImporter* importer = (ObjectImporter*)userData;
        if (importer != nullptr)
            importer->_handle_object_end_model_xml_element(name);
    }

    void XMLCALL _BBS_3MF_Importer::ObjectImporter::_handle_object_xml_characters(void* userData, const XML_Char* s, int len)
    {
        ObjectImporter* importer = (ObjectImporter*)userData;
        if (importer != nullptr)
            importer->_handle_object_xml_characters(s, len);
    }

    bool _BBS_3MF_Importer::ObjectImporter::_extract_object_from_archive(mz_zip_archive& archive, const mz_zip_archive_file_stat& stat)
    {
        if (stat.m_uncomp_size == 0) {
            top_importer->add_error("Found invalid size for "+object_path);
            return false;
        }

        object_xml_parser = XML_ParserCreate(nullptr);
        if (object_xml_parser == nullptr) {
            top_importer->add_error("Unable to create parser for "+object_path);
            return false;
        }

        XML_SetUserData(object_xml_parser, (void*)this);
        XML_SetElementHandler(object_xml_parser, _BBS_3MF_Importer::ObjectImporter::_handle_object_start_model_xml_element, _BBS_3MF_Importer::ObjectImporter::_handle_object_end_model_xml_element);
        XML_SetCharacterDataHandler(object_xml_parser, _BBS_3MF_Importer::ObjectImporter::_handle_object_xml_characters);

        struct CallbackData
        {
            XML_Parser& parser;
            _BBS_3MF_Importer::ObjectImporter& importer;
            const mz_zip_archive_file_stat& stat;

            CallbackData(XML_Parser& parser, _BBS_3MF_Importer::ObjectImporter& importer, const mz_zip_archive_file_stat& stat)
                : parser(parser), importer(importer), stat(stat)
            {}
        };

        CallbackData data(object_xml_parser, *this, stat);

        mz_bool res = 0;

        try
        {
            mz_file_write_func callback = [](void* pOpaque, mz_uint64 file_ofs, const void* pBuf, size_t n)->size_t {
                CallbackData* data = (CallbackData*)pOpaque;
                const bool parse_ok = XML_Parse(data->parser, (const char*)pBuf, (int)n,
                    (file_ofs + n == data->stat.m_uncomp_size) ? 1 : 0) != XML_STATUS_ERROR;
                if (!parse_ok || data->importer.object_parse_error()) {
                    char error_buf[1024];
                    ::snprintf(error_buf, 1024, "Error (%s) while parsing '%s' at line %d",
                        data->importer.object_parse_error_message(), data->stat.m_filename,
                        (int)XML_GetCurrentLineNumber(data->parser));
                    throw Slic3r::FileIOError(error_buf);
                }
                return n;
            };
            res = mz_zip_reader_extract_to_callback(&archive, stat.m_file_index, callback, &data, 0);
        }
        catch (const version_error& e)
        {
            std::string error_message = std::string(e.what()) + " for " + object_path;
            throw Slic3r::FileIOError(error_message);
        }
        catch (std::exception& e)
        {
            std::string error_message = std::string(e.what()) + " for " + object_path;
            top_importer->add_error(error_message);
            return false;
        }

        if (res == 0) {
            top_importer->add_error("Error while extracting model data from zip archive for " + object_path);
            return false;
        }

        return true;
    }


    class _BBS_3MF_Exporter : public _BBS_3MF_Base
    {
        struct BuildItem
        {
            std::string path;
            unsigned int id;
            Transform3d transform;
            bool printable;
            bool auto_drop;

            BuildItem(std::string const & path, unsigned int id, const Transform3d& transform, const bool printable, const bool auto_drop)
                : path(path)
                , id(id)
                , transform(transform)
                , printable(printable)
                , auto_drop(auto_drop)
            {
            }
        };

        //BBS: change volume to seperate objects
        /*struct Offsets
        {
            unsigned int first_vertex_id;
            unsigned int first_triangle_id;
            unsigned int last_triangle_id;

            Offsets(unsigned int first_vertex_id)
                : first_vertex_id(first_vertex_id)
                , first_triangle_id(-1)
                , last_triangle_id(-1)
            {
            }
        };*/

        //typedef std::map<const ModelVolume*, Offsets> VolumeToOffsetsMap;
        typedef std::map<const ModelVolume*, int> VolumeToObjectIDMap;

        struct ObjectData
        {
            ModelObject const * object;
            int backup_id;
            int object_id = 0;
            std::string sub_path;
            bool share_mesh = false;
            VolumeToObjectIDMap volumes_objectID;
            VolumeToThreeMfExportTextureMap volume_texture_resources;
        };

        typedef std::vector<BuildItem> BuildItemsList;
        typedef std::map<ModelObject const *, ObjectData> ObjectToObjectDataMap;

        bool m_fullpath_sources{ true };
        bool m_zip64 { true };
        bool m_production_ext { false };    // save with Production Extention
        bool m_skip_static{ false };        // not save mesh and other big static contents
        bool m_from_backup_save{ false };   // the object save is from backup store
        bool m_split_model { false };       // save object per file with Production Extention
        bool m_save_gcode { false };        // whether to save gcode for normal save
        bool m_skip_model { false };        // skip model when exporting .gcode.3mf
        bool m_skip_auxiliary { false };    // skip normal axuiliary files
        bool m_use_loaded_id { false };        // whether to use loaded id for identify_id
        bool m_share_mesh { false };        // whether to share mesh between objects
        bool m_upload_to_printer { false };  // whether to upload to printer
        std::string m_thumbnail_middle = PRINTER_THUMBNAIL_MIDDLE_FILE;
        std::string m_thumbnail_small  = PRINTER_THUMBNAIL_SMALL_FILE;
        std::map<void const *, std::pair<ObjectData*, ModelVolume const *>> m_shared_meshes;
        std::map<ModelVolume const *, std::pair<std::string, int>> m_volume_paths;
    public:
        //BBS: add plate data related logic

        // add backup logic
        //bool save_model_to_file(const std::string& filename, Model& model, PlateDataPtrs& plate_data_list, std::vector<Preset*>& project_presets, const DynamicPrintConfig* config, bool fullpath_sources, const std::vector<ThumbnailData*>& thumbnail_data, bool zip64, bool skip_static, Export3mfProgressFn proFn = nullptr, bool silence = false);

        bool save_model_to_file(StoreParams& store_params);
        // add backup logic
        bool save_object_mesh(const std::string& temp_path, ModelObject const & object, int obj_id);
        static void add_transformation(std::stringstream &stream, const Transform3d &tr);

        bool CxCloud_save_gcode_3mf(const CxCloudGcodeStoreParameter& paramter);

    private:
        //BBS: add plate data related logic
        bool _save_model_to_file(const std::string& filename,
            Model& model, PlateDataPtrs& plate_data_list,
            std::vector<Preset*>& project_presets,
            const DynamicPrintConfig* config,
            const std::vector<ThumbnailData*>& thumbnail_data,
            const std::vector<ThumbnailData *>& no_light_thumbnail_data,
            const std::vector<ThumbnailData*>& top_thumbnail_data,
            const std::vector<ThumbnailData*>& pick_thumbnail_data,
            Export3mfProgressFn proFn,
            const std::vector<ThumbnailData*>& calibration_data,
            const std::vector<PlateBBoxData*>& id_bboxes,
            BBLProject* project = nullptr,
            int export_plate_idx = -1,
            En3mfType type_3mf = En3mfType::From_Creality);

        bool _add_file_to_archive(mz_zip_archive& archive, const std::string & path_in_zip, const std::string & file_path);

        bool _add_content_types_file_to_archive(mz_zip_archive& archive, const Model *model = nullptr);

        bool _add_thumbnail_file_to_archive(mz_zip_archive& archive, const ThumbnailData& thumbnail_data, const char* local_path, int index, bool generate_small_thumbnail = false);
        bool _add_upload_thumbnail_file_to_archive(mz_zip_archive& archive, const ThumbnailData& thumbnail_data, const char* local_path, int index, bool generate_small_thumbnail = false);
        bool _add_calibration_file_to_archive(mz_zip_archive& archive, const ThumbnailData& thumbnail_data, int index);
        bool _add_bbox_file_to_archive(mz_zip_archive& archive, const PlateBBoxData& id_bboxes, int index);
        bool _add_relationships_file_to_archive(mz_zip_archive &                archive,
                                                std::string const &             from    = {},
                                                std::vector<std::string> const &targets = {},
                                                std::vector<std::string> const &types   = {},
                                                PackingTemporaryData            data    = PackingTemporaryData(),
                                                int export_plate_idx = -1) const;
        bool _add_model_file_to_archive(const std::string& filename, mz_zip_archive& archive, const Model& model, ObjectToObjectDataMap& objects_data, Export3mfProgressFn proFn = nullptr, BBLProject* project = nullptr, En3mfType type_3mf = En3mfType::From_Creality) const;
        bool _add_object_to_model_stream(mz_zip_writer_staged_context &context, ObjectData const &object_data) const;
        void _add_object_components_to_stream(std::stringstream &stream, ObjectData const &object_data) const;
        //BBS: change volume to seperate objects
        bool _add_mesh_to_object_stream(std::function<bool(std::string &, bool)> const &flush, ObjectData const &object_data) const;
        bool _add_build_to_model_stream(std::stringstream& stream, const BuildItemsList& build_items) const;
        bool _add_cut_information_file_to_archive(mz_zip_archive& archive, Model& model);
        bool _add_layer_height_profile_file_to_archive(mz_zip_archive& archive, Model& model);
        bool _add_layer_config_ranges_file_to_archive(mz_zip_archive& archive, Model& model);
        bool _add_brim_ear_points_file_to_archive(mz_zip_archive& archive, Model& model);
        bool _add_sla_support_points_file_to_archive(mz_zip_archive& archive, Model& model);
        bool _add_sla_drain_holes_file_to_archive(mz_zip_archive& archive, Model& model);
        bool _add_print_config_file_to_archive(mz_zip_archive& archive, const DynamicPrintConfig &config);
        //BBS: add project config file logic for json format
        bool _add_project_config_file_to_archive(mz_zip_archive& archive, const DynamicPrintConfig &config, Model& model, En3mfType type_3mf = En3mfType::From_Creality);
        //BBS: add project embedded preset files
        bool _add_project_embedded_presets_to_archive(mz_zip_archive& archive, Model& model, std::vector<Preset*> project_presets);
        bool _add_model_config_file_to_archive(mz_zip_archive& archive, const Model& model, PlateDataPtrs& plate_data_list, const ObjectToObjectDataMap &objects_data, int export_plate_idx = -1, bool save_gcode = true, bool use_loaded_id = false);
        bool _add_slice_info_config_file_to_archive(mz_zip_archive &archive, const Model &model, PlateDataPtrs &plate_data_list, const ObjectToObjectDataMap &objects_data, const DynamicPrintConfig& config, En3mfType type_3mf = En3mfType::From_Creality);
        bool _add_creality_config_file_to_archive(mz_zip_archive& archive, const DynamicPrintConfig& config);
        bool _add_gcode_file_to_archive(mz_zip_archive& archive, const Model& model, PlateDataPtrs& plate_data_list, Export3mfProgressFn proFn = nullptr);
        bool _add_custom_gcode_per_print_z_file_to_archive(mz_zip_archive& archive, Model& model, const DynamicPrintConfig* config);
        bool _add_auxiliary_dir_to_archive(mz_zip_archive &archive, const std::string &aux_dir, PackingTemporaryData &data);
        bool _add_assembly_tree_file_to_archive(mz_zip_archive& archive, const Model& model);
        bool _add_assembly_steps_json_file_to_archive(mz_zip_archive& archive, const Model& model);
        bool _add_assembly_model_file_to_archive(mz_zip_archive& archive, const Model& model);

        static int convert_instance_id_to_resource_id(const Model& model, int obj_id, int instance_id)
        {
            int resource_id = 1;

            for (int i = 0; i < obj_id; ++i)
            {
                resource_id += model.objects[i]->volumes.size() + 1;
            }

            resource_id += model.objects[obj_id]->volumes.size();

            return resource_id;
        }
    };

    bool _BBS_3MF_Exporter::CxCloud_save_gcode_3mf(const CxCloudGcodeStoreParameter& parameter)
    {
		mz_zip_archive archive;
		mz_zip_zero_struct(&archive);

		if (!open_zip_writer(&archive, parameter.gcode_3mf))
		{
			return false;
		}

		struct close_lock
		{
			mz_zip_archive& archive;
			std::string const* filename;

			~close_lock()
			{
				close_zip_writer(&archive);
				if (filename)
				{
					boost::system::error_code ec;
					boost::filesystem::remove(*filename, ec);
				}
			}
		} lock{ archive, &parameter.gcode_3mf };

		// Adds content types file ("[Content_Types].xml";).
		if (!_add_content_types_file_to_archive(archive))
		{
			return false;
		}

        //face image
        if (boost::filesystem::exists(parameter.face_image_file))
        {
			std::string dst_in_3mf = "Metadata/face_image.png";
			if (!_add_file_to_archive(archive, dst_in_3mf, parameter.face_image_file))
			{
				return false;
			}
        }

        //config image
        if (boost::filesystem::exists(parameter.face_image_file))
        {
			std::string dst_in_3mf = "Metadata/config_image.png";
			if (!_add_file_to_archive(archive, dst_in_3mf, parameter.face_image_file))
			{
				return false;
			}
        }

        //gcode file
        for (auto &gcode_file : parameter.gcode_files)
        {
            if (!boost::filesystem::exists(gcode_file.second))
            {
                continue;
            }

            std::string dst_in_3mf = (boost::format("Metadata/plate_%1%.gcode") % (gcode_file.first)).str();
			if (!_add_file_to_archive(archive, dst_in_3mf, gcode_file.second))
			{
				return false;
			}
        }

        //thumbnail file
		for (auto& thumbnail_file : parameter.thumbnail_files)
		{
			if (!boost::filesystem::exists(thumbnail_file.second))
			{
				continue;
			}

			std::string dst_in_3mf = (boost::format("Metadata/plate_%1%.png") % (thumbnail_file.first)).str();
			if (!_add_file_to_archive(archive, dst_in_3mf, thumbnail_file.second))
			{
				return false;
			}
		}

		//thumbnail file
		for (auto& md5_file : parameter.gcode_md5_files)
		{
			if (!boost::filesystem::exists(md5_file.second))
			{
				continue;
			}

			std::string dst_in_3mf = (boost::format("Metadata/plate_%1%.gcode.md5") % (md5_file.first)).str();
			if (!_add_file_to_archive(archive, dst_in_3mf, md5_file.second))
			{
				return false;
			}
		}

		//add the project_setting file
		if (parameter.config)
		{
            const std::string mapping_error = validate_project_filament_mapping(*parameter.config);
            if (!mapping_error.empty()) {
                add_error("Invalid project filament nozzle mapping: " + mapping_error);
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": " << mapping_error;
                return false;
            }
			const std::string& temp_path = parameter.work_directory;
			std::string temp_file = temp_path + std::string("/") + "_temp_xxxx.config";
			std::string        version{ CREALITYPRINT_VERSION };
			parameter.config->save_to_json(temp_file, std::string("project_settings"), std::string("project"), version);
			if (!_add_file_to_archive(archive, BBS_PROJECT_CONFIG_FILE, temp_file))
			{
				return false;
			}
		}

		// Adds relationships file ("_rels/.rels").
		PackingTemporaryData temp_data;
		if (!_add_relationships_file_to_archive(archive, {}, {}, {}, temp_data, -1))
		{
			BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", _add_relationships_file_to_archive failed\n");
			return false;
		}

        //add "Metadata/slice_info.config"
        {
			std::stringstream stream;
			// Store mesh transformation in full precision, as the volumes are stored transformed and they need to be transformed back
			// when loaded as accurately as possible.
			stream << std::setprecision(std::numeric_limits<double>::max_digits10);
			stream << std::setiosflags(std::ios::fixed) << std::setprecision(2);

			stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";

			stream << "<" << CONFIG_TAG << ">\n";
			// save slice header for debug
			stream << "  <" << SLICE_HEADER_TAG << ">\n";		
			stream << "    <" << SLICE_HEADER_ITEM_TAG << " " << KEY_ATTR << "=\"" << "X-CX-Client-Type" << "\" " << VALUE_ATTR << "=\"" << "creality_print" << "\"/>\n";
			stream << "    <" << SLICE_HEADER_ITEM_TAG << " " << KEY_ATTR << "=\"" << "X-CX-Client-Version" << "\" " << VALUE_ATTR << "=\"" << convert_to_full_version(CREALITYPRINT_VERSION) << "\"/>\n";
			stream << "  </" << SLICE_HEADER_TAG << ">\n";
			stream << "</" << CONFIG_TAG << ">\n";

			std::string out = stream.str();
			if (!mz_zip_writer_add_mem(&archive, SLICE_INFO_CONFIG_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) 
            {
				return false;
			}
        }

        // Adds model file ("3D/3dmodel.model").
        {
			// write model rels
            std::vector<std::string> object_paths;
			_add_relationships_file_to_archive(archive, MODEL_RELS_FILE, object_paths, { "http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel" });
        
			std::stringstream stream;
			stream.str("");
			stream.clear();
			stream << std::setprecision(std::numeric_limits<float>::max_digits10);

			stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
			stream << "<" << MODEL_TAG << " unit=\"millimeter\" xml:lang=\"en-US\" xmlns=\"http://schemas.microsoft.com/3dmanufacturing/core/2015/02\"";
			stream << " xmlns:p=\"http://schemas.microsoft.com/3dmanufacturing/production/2015/06\" requiredextensions=\"p\"";
			stream << ">\n";

            std::map<std::string, std::string> metadata_item_map;
            metadata_item_map["cloud_model_id"]        = parameter.model_id;
            metadata_item_map["cloud_model_name"]      = parameter.model_name;
            metadata_item_map["cloud_model_user"]      = parameter.model_user;
            metadata_item_map["cloud_model_copyright"] = parameter.model_copyright;

			metadata_item_map[BBL_APPLICATION_TAG] = (boost::format("%1% V%2% %3%") % "Creality_Print" % CREALITYPRINT_VERSION % PROJECT_VERSION_EXTRA).str();

			for (auto item : metadata_item_map) 
            {
				stream << " <" << METADATA_TAG << " name=\"" << item.first << "\">" << xml_escape(item.second) << "</" << METADATA_TAG << ">\n";
			}

            //the empty resources tag
			stream << " <" << RESOURCES_TAG << ">\n";
			stream << " </" << RESOURCES_TAG << ">\n";

            //the empty build tag
			stream << " <" << BUILD_TAG << ">\n";
			stream << " </" << BUILD_TAG << ">\n";

            stream << "</" << MODEL_TAG << ">\n";

			std::string out = stream.str();
			if (!mz_zip_writer_add_mem(&archive, MODEL_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION))
			{
				return false;
			}
        }

        //
		if (!mz_zip_writer_finalize_archive(&archive)) 
        {
			return false;
		}

        //do not remove the file if success
        lock.filename = nullptr;
        return true;
    }

    bool _BBS_3MF_Exporter::save_model_to_file(StoreParams& store_params)
    {
        clear_errors();
        m_fullpath_sources = store_params.strategy & SaveStrategy::FullPathSources;
        m_zip64 = store_params.strategy & SaveStrategy::Zip64;
        m_production_ext = store_params.strategy & SaveStrategy::ProductionExt;

        m_skip_static = store_params.strategy & SaveStrategy::SkipStatic;
        m_split_model = store_params.strategy & SaveStrategy::SplitModel;
        m_save_gcode = store_params.strategy & SaveStrategy::WithGcode;
        m_skip_model  = store_params.strategy & SaveStrategy::SkipModel;
        m_skip_auxiliary = store_params.strategy & SaveStrategy::SkipAuxiliary;
        m_share_mesh       = store_params.strategy & SaveStrategy::ShareMesh;
        m_from_backup_save = store_params.strategy & SaveStrategy::Backup;

        m_use_loaded_id = store_params.strategy & SaveStrategy::UseLoadedId;
        m_upload_to_printer = store_params.strategy & SaveStrategy::UploadToPrinter;

        if (auto info = store_params.model->model_info) {
            if (auto iter = info->metadata_items.find("Thumbnail_Small"); iter != info->metadata_items.end())
                m_thumbnail_small = iter->second;
            if (auto iter = info->metadata_items.find("Thumbnail_Middle"); iter != info->metadata_items.end())
                m_thumbnail_middle = iter->second;
        }
        boost::system::error_code ec;
        std::string filename = std::string(store_params.path);
        boost::filesystem::remove(filename + ".tmp", ec);

        bool result = _save_model_to_file(filename + ".tmp", *store_params.model, store_params.plate_data_list, store_params.project_presets, store_params.config,
                                          store_params.thumbnail_data, store_params.no_light_thumbnail_data, store_params.top_thumbnail_data, store_params.pick_thumbnail_data,
                                          store_params.proFn, store_params.calibration_thumbnail_data,
                                          store_params.id_bboxes, store_params.project, store_params.export_plate_idx, store_params.type_3mf);
        if (result) {
            std::string compatibility_error;
            if (!m_from_backup_save && store_params.config != nullptr &&
                !make_dual_wall_3mf_compatible(filename + ".tmp", *store_params.config, compatibility_error)) {
                add_error("Failed to make dual-wall 3MF compatible: " + compatibility_error);
                boost::filesystem::remove(filename + ".tmp", ec);
                return false;
            }
            boost::filesystem::rename(filename + ".tmp", filename, ec);
            if (ec) {
                add_error("Failed to rename file: " + ec.message());
                boost::filesystem::remove(filename + ".tmp", ec);
                return false;
            }
            if (!(store_params.strategy & SaveStrategy::Silence))
                save_string_file(store_params.model->get_backup_path() + "/origin.txt", filename);
        }
        return result;
    }

    // backup mesh-only
    bool _BBS_3MF_Exporter::save_object_mesh(const std::string& temp_path, ModelObject const & object, int obj_id)
    {
        m_production_ext = true;
        m_from_backup_save = true;
        Model const & model = *object.get_model();

        mz_zip_archive archive;
        mz_zip_zero_struct(&archive);
        auto filename = boost::format("3D/Objects/object_%d.model") % obj_id;
        std::string filepath = temp_path + "/" + filename.str();
        std::string filepath_tmp = filepath + ".tmp";
        boost::system::error_code ec;
        boost::filesystem::remove(filepath_tmp, ec);
        if (!open_zip_writer(&archive, filepath_tmp)) {
            add_error("Unable to open the file"+filepath_tmp);
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to open the file\n");
            return false;
        }

        struct close_lock
        {
            mz_zip_archive & archive;
            std::string const * filename;
            void close() {
                close_zip_writer(&archive);
                filename = nullptr;
            }
            ~close_lock() {
                if (filename) {
                    close_zip_writer(&archive);
                    boost::system::error_code ec;
                    boost::filesystem::remove(*filename, ec);
                }
            }
        } lock{archive, &filepath_tmp};

        ObjectToObjectDataMap objects_data;
        auto & volumes_objectID = objects_data.insert({&object, {&object, obj_id}}).first->second.volumes_objectID;
        unsigned int volume_count = 0;
        for (ModelVolume *volume : object.volumes) {
            if (volume == nullptr) continue;
            volumes_objectID.insert({volume, (++volume_count << 16 | obj_id)});
        }

        if (!_add_model_file_to_archive(filename.str(), archive, model, objects_data) ||
            !mz_zip_writer_finalize_archive(&archive))
            return false;

        lock.close();
        boost::filesystem::rename(filepath_tmp, filepath, ec);
        if (ec) {
            add_error("Failed to publish object mesh archive: " + ec.message());
            boost::filesystem::remove(filepath_tmp, ec);
            return false;
        }
        return true;
    }

    //BBS: add plate data related logic
    bool _BBS_3MF_Exporter::_save_model_to_file(const std::string& filename,
        Model& model,
        PlateDataPtrs& plate_data_list,
        std::vector<Preset*>& project_presets,
        const DynamicPrintConfig* config,
        const std::vector<ThumbnailData*>& thumbnail_data,
        const std::vector<ThumbnailData*>& no_light_thumbnail_data,
        const std::vector<ThumbnailData*>& top_thumbnail_data,
        const std::vector<ThumbnailData*>& pick_thumbnail_data,
        Export3mfProgressFn proFn,
        const std::vector<ThumbnailData*>& calibration_data,
        const std::vector<PlateBBoxData*>& id_bboxes,
        BBLProject* project,
        int export_plate_idx,
        En3mfType type_3mf)
    {
        PackingTemporaryData temp_data;

        mz_zip_archive archive;
        mz_zip_zero_struct(&archive);

        bool cb_cancel = false;

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ <<
                boost::format(",before open zip writer, m_skip_static %1%, m_save_gcode %2%, m_use_loaded_id %3%")%m_skip_static %m_save_gcode %m_use_loaded_id;
        if (proFn) {
            proFn(EXPORT_STAGE_OPEN_3MF, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        if (!open_zip_writer(&archive, filename)) {
            add_error("Unable to open the file"+filename);
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to open the file\n");
            return false;
        }

        struct close_lock
        {
            mz_zip_archive & archive;
            std::string const * filename;
            ~close_lock() {
                close_zip_writer(&archive);
                if (filename) {
                    boost::system::error_code ec;
                    boost::filesystem::remove(*filename, ec);
                }
            }
        } lock{ archive, &filename};

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", before add _add_content_types_file_to_archive\n");
        if (proFn) {
            proFn(EXPORT_STAGE_CONTENT_TYPES, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        // Adds content types file ("[Content_Types].xml";).
        // The content of this file is the same for each CrealityPrint 3mf.
        if (!_add_content_types_file_to_archive(archive, &model)) {
            return false;
        }

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(",before add thumbnails, count %1%") % thumbnail_data.size();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(",top&&pick thumbnails, count %1%")%top_thumbnail_data.size();

        //BBS: add thumbnail for each plate
        if (!m_skip_static) {
            std::vector<bool> thumbnail_status(plate_data_list.size(), false);
            std::vector<bool> no_light_thumbnail_status(plate_data_list.size(), false);
            std::vector<bool> top_thumbnail_status(plate_data_list.size(), false);
            std::vector<bool> pick_thumbnail_status(plate_data_list.size(), false);

            if ((thumbnail_data.size() > 0)&&(thumbnail_data.size() > plate_data_list.size())) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", thumbnail_data size %1% > plate count %2%")
                    % thumbnail_data.size() %plate_data_list.size();
                return false;
            }
            if ((no_light_thumbnail_data.size() > 0) && (no_light_thumbnail_data.size() > plate_data_list.size())) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", no_light_thumbnail_data size %1% > plate count %2%") %
                    no_light_thumbnail_data.size() % plate_data_list.size();
                return false;
            }
            if ((top_thumbnail_data.size() > 0)&&(top_thumbnail_data.size() > plate_data_list.size())) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", top_thumbnail_data size %1% > plate count %2%")
                    % top_thumbnail_data.size() %plate_data_list.size();
                return false;
            }
            if ((pick_thumbnail_data.size() > 0)&&(pick_thumbnail_data.size() > plate_data_list.size())) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", pick_thumbnail_data size %1% > plate count %2%")
                    % pick_thumbnail_data.size() %plate_data_list.size();
                return false;
            }
            if (top_thumbnail_data.size() != pick_thumbnail_data.size()) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", top_thumbnail_data size %1% != pick_thumbnail_data size %2%")
                    % top_thumbnail_data.size() %pick_thumbnail_data.size();
                return false;
            }

            if (proFn) {
                proFn(EXPORT_STAGE_ADD_THUMBNAILS, 0, plate_data_list.size(), cb_cancel);
                if (cb_cancel)
                    return false;
            }

            for (unsigned int index = 0; index < thumbnail_data.size(); index++)
            {
                if (thumbnail_data[index]->is_valid())
                {
                    if(m_upload_to_printer)  //BBS: when upload multi plate gcode(3mf) to printer
                    {
                        if (!_add_upload_thumbnail_file_to_archive(archive, *thumbnail_data[index], "Metadata/plate", index, true)) {
                            return false;
                        }
                    }
                    else {
                        if (!_add_thumbnail_file_to_archive(archive, *thumbnail_data[index], "Metadata/plate", index, true)) {
                            return false;
                        }
                    }


                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(",add thumbnail %1%'s data into 3mf")%(index+1);
                    thumbnail_status[index] = true;
                }
            }

            for (unsigned int index = 0; index < no_light_thumbnail_data.size(); index++) {
                if (no_light_thumbnail_data[index]->is_valid()) {
                    if (!_add_thumbnail_file_to_archive(archive, *no_light_thumbnail_data[index], "Metadata/plate_no_light", index)) {
                        return false;
                    }

                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(",add no light thumbnail %1%'s data into 3mf") % (index + 1);
                    thumbnail_status[index] = true;
                }
            }
            // Adds the file Metadata/top_i.png and Metadata/pick_i.png
            for (unsigned int index = 0; index < top_thumbnail_data.size(); index++)
            {
                if (top_thumbnail_data[index]->is_valid())
                {
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(",add top thumbnail %1%'s data into 3mf")%(index+1);
                    if (!_add_thumbnail_file_to_archive(archive, *top_thumbnail_data[index], "Metadata/top", index)) {
                        return false;
                    }
                    top_thumbnail_status[index] = true;
                }

                if (pick_thumbnail_data[index]->is_valid())
                {
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(",add pick thumbnail %1%'s data into 3mf")%(index+1);
                    if (!_add_thumbnail_file_to_archive(archive, *pick_thumbnail_data[index], "Metadata/pick", index)) {
                        return false;
                    }
                    pick_thumbnail_status[index] = true;
                }
            }

            for (int i = 0; i < plate_data_list.size(); i++) {
                PlateData *plate_data = plate_data_list[i];

                if (!thumbnail_status[i] && !plate_data->thumbnail_file.empty() && (boost::filesystem::exists(plate_data->thumbnail_file))){
                    std::string dst_in_3mf = (boost::format("Metadata/plate_%1%.png") % (i + 1)).str();
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", add thumbnail %1% from file %2%") % (i+1) %plate_data->thumbnail_file;

                    if (!_add_file_to_archive(archive, dst_in_3mf, plate_data->thumbnail_file)) {
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", add thumbnail %1% from file %2% failed\n") % (i+1) %plate_data->thumbnail_file;
                        return false;
                    }
                }

                if (!no_light_thumbnail_status[i] && !plate_data->no_light_thumbnail_file.empty() && (boost::filesystem::exists(plate_data->no_light_thumbnail_file))){
                    std::string dst_in_3mf = (boost::format("Metadata/plate_no_light_%1%.png") % (i + 1)).str();
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", add no light thumbnail %1% from file %2%") % (i+1) %plate_data->no_light_thumbnail_file;

                    if (!_add_file_to_archive(archive, dst_in_3mf, plate_data->no_light_thumbnail_file)) {
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", add no light thumbnail %1% from file %2% failed\n") % (i+1) %plate_data->no_light_thumbnail_file;
                        return false;
                    }
                }

                if (!top_thumbnail_status[i] && !plate_data->top_file.empty() && (boost::filesystem::exists(plate_data->top_file))){
                    std::string dst_in_3mf = (boost::format("Metadata/top_%1%.png") % (i + 1)).str();

                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", add top thumbnail %1% from file %2%") % (i+1) %plate_data->top_file;
                    if (!_add_file_to_archive(archive, dst_in_3mf, plate_data->top_file)) {
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", add top thumbnail %1% failed") % (i+1);
                        return false;
                    }
                    top_thumbnail_status[i] = true;
                }

                if (!pick_thumbnail_status[i] && !plate_data->pick_file.empty() && (boost::filesystem::exists(plate_data->pick_file))){
                    std::string dst_in_3mf = (boost::format("Metadata/pick_%1%.png") % (i + 1)).str();

                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", add pick thumbnail %1% from file %2%") % (i+1) %plate_data->pick_file;
                    if (!_add_file_to_archive(archive, dst_in_3mf, plate_data->pick_file)) {
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", add pick thumbnail %1% failed") % (i+1);
                        return false;
                    }
                    pick_thumbnail_status[i] = true;
                }
            }
            if (proFn) {
                proFn(EXPORT_STAGE_ADD_THUMBNAILS, plate_data_list.size(), plate_data_list.size(), cb_cancel);
                if (cb_cancel)
                    return false;
            }
        }

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(",before add calibration thumbnails, count %1%\n")%calibration_data.size();
        //BBS add calibration thumbnail for each plate
        if (!m_skip_static && calibration_data.size() > 0) {
            // Adds the file Metadata/calibration_p[X].png.
            for (unsigned int index = 0; index < calibration_data.size(); index++)
            {
                if (proFn) {
                    proFn(EXPORT_STAGE_ADD_THUMBNAILS, index, calibration_data.size(), cb_cancel);
                    if (cb_cancel)
                        return false;
                }

                if (calibration_data[index]->is_valid())
                {
                    if (!_add_calibration_file_to_archive(archive, *calibration_data[index], index)) {
                        close_zip_writer(&archive);
                        return false;
                    }
                }
            }
        }

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(",before add calibration boundingbox, count %1%\n")%id_bboxes.size();
        if (!m_skip_static && id_bboxes.size() > 0) {
            // Adds the file Metadata/calibration_p[X].png.
            for (unsigned int index = 0; index < id_bboxes.size(); index++)
            {
                // BBS: save bounding box to json
                if (id_bboxes[index]->is_valid()) {
                    if (!_add_bbox_file_to_archive(archive, *id_bboxes[index], index)) {
                        close_zip_writer(&archive);
                        return false;
                    }
                }
            }
        }

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", before add models\n");
        if (proFn) {
            proFn(EXPORT_STAGE_ADD_MODELS, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        // Adds model file ("3D/3dmodel.model").
        // This is the one and only file that contains all the geometry (vertices and triangles) of all ModelVolumes.
        ObjectToObjectDataMap objects_data;
        //if (!m_skip_model)
        {
            if (!_add_model_file_to_archive(filename, archive, model, objects_data, proFn, project, type_3mf)) { return false; }

            // Adds layer height profile file ("Metadata/Slic3r_PE_layer_heights_profile.txt").
            // All layer height profiles of all ModelObjects are stored here, indexed by 1 based index of the ModelObject in Model.
            // The index differes from the index of an object ID of an object instance of a 3MF file!
            if (!_add_layer_height_profile_file_to_archive(archive, model)) {
                close_zip_writer(&archive);
                return false;
            }

            // BBS progress point
            /*BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format("export 3mf EXPORT_STAGE_ADD_LAYER_RANGE\n");
            if (proFn) {
                proFn(EXPORT_STAGE_ADD_LAYER_RANGE, 0, 1, cb_cancel);
                if (cb_cancel)
                    return false;
            }*/

            // Adds layer config ranges file ("Metadata/Slic3r_PE_layer_config_ranges.txt").
            // All layer height profiles of all ModelObjects are stored here, indexed by 1 based index of the ModelObject in Model.
            // The index differes from the index of an object ID of an object instance of a 3MF file!
            if (!_add_layer_config_ranges_file_to_archive(archive, model)) {
                close_zip_writer(&archive);
                return false;
            }

            if (!_add_brim_ear_points_file_to_archive(archive, model)) {
                close_zip_writer(&archive);
                return false;
            }

            // BBS progress point
            /*BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format("export 3mf EXPORT_STAGE_ADD_SUPPORT\n");
            if (proFn) {
                proFn(EXPORT_STAGE_ADD_SUPPORT, 0, 1, cb_cancel);
                if (cb_cancel)
                    return false;
            }

            // Adds sla support points file ("Metadata/Slic3r_PE_sla_support_points.txt").
            // All  sla support points of all ModelObjects are stored here, indexed by 1 based index of the ModelObject in Model.
            // The index differes from the index of an object ID of an object instance of a 3MF file!
            if (!_add_sla_support_points_file_to_archive(archive, model)) {
                return false;
            }

            if (!_add_sla_drain_holes_file_to_archive(archive, model)) {
                return false;
            }*/

            // BBS progress point
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", before add custom gcodes\n");
            if (proFn) {
                proFn(EXPORT_STAGE_ADD_CUSTOM_GCODE, 0, 1, cb_cancel);
                if (cb_cancel) return false;
            }

            // Adds custom gcode per height file ("Metadata/Prusa_Slicer_custom_gcode_per_print_z.xml").
            // All custom gcode per height of whole Model are stored here
            if (!_add_custom_gcode_per_print_z_file_to_archive(archive, model, config)) { return false; }

            // BBS progress point
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", before add project_settings\n");
            if (proFn) {
                proFn(EXPORT_STAGE_ADD_PRINT_CONFIG, 0, 1, cb_cancel);
                if (cb_cancel) return false;
            }

            // Adds slic3r print config file ("Metadata/Slic3r_PE.config").
            // This file contains the content of FullPrintConfig / SLAFullPrintConfig.
            if (config != nullptr) {
                // BBS: change to json format
                // if (!_add_print_config_file_to_archive(archive, *config)) {
                if (!_add_project_config_file_to_archive(archive, *config, model)) { return false; }
            }

            // BBS progress point
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", before add project embedded settings\n");
            if (proFn) {
                proFn(EXPORT_STAGE_ADD_CONFIG_FILE, 0, 1, cb_cancel);
                if (cb_cancel) return false;
            }

            // BBS: add project config
            if (project_presets.size() > 0) {
                // BBS: add project embedded preset files
                if (!_add_project_embedded_presets_to_archive(archive, model, project_presets))
                    return false;

                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", finished add project embedded settings, size %1%\n")%project_presets.size();
                if (proFn) {
                    proFn(EXPORT_STAGE_ADD_PROJECT_CONFIG, 0, 1, cb_cancel);
                    if (cb_cancel) return false;
                }
            }
        }

        // add plate_N.gcode.md5 to file
        if (!m_skip_static && m_save_gcode) {
            for (int i = 0; i < plate_data_list.size(); i++) {
                PlateData *plate_data = plate_data_list[i];
                if (!plate_data->gcode_file.empty() && plate_data->is_sliced_valid && boost::filesystem::exists(plate_data->gcode_file)) {
                    unsigned char digest[16];
                    MD5_CTX       ctx;
                    MD5_Init(&ctx);
                    auto                        src_gcode_file = plate_data->gcode_file;
                    boost::filesystem::ifstream ifs(src_gcode_file, std::ios::binary);
                    std::string                 buf(64 * 1024, 0);
                    const std::size_t &         size      = boost::filesystem::file_size(src_gcode_file);
                    std::size_t                 left_size = size;
                    while (ifs) {
                        ifs.read(buf.data(), buf.size());
                        int read_bytes = ifs.gcount();
                        MD5_Update(&ctx, (unsigned char *) buf.data(), read_bytes);
                    }
                    MD5_Final(digest, &ctx);
                    char md5_str[33];
                    for (int j = 0; j < 16; j++) { sprintf(&md5_str[j * 2], "%02X", (unsigned int) digest[j]); }
                    plate_data->gcode_file_md5 = std::string(md5_str);
                    std::string target_file    = (boost::format("Metadata/plate_%1%.gcode.md5") % (plate_data->plate_index + 1)).str();
                    if (!mz_zip_writer_add_mem(&archive, target_file.c_str(), (const void *) plate_data->gcode_file_md5.c_str(), plate_data->gcode_file_md5.length(),
                                               MZ_DEFAULT_COMPRESSION)) {
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__
                                                 << boost::format(", store  gcode md5 to 3mf's %1%,  length %2%, failed\n") %target_file %plate_data->gcode_file_md5.length();
                        return false;
                    }
                }
            }
        }

        // Adds gcode files ("Metadata/plate_1.gcode, plate_2.gcode, ...)
        // Before _add_model_config_file_to_archive, because we modify plate_data
        //if (!m_skip_static && !_add_gcode_file_to_archive(archive, model, plate_data_list, proFn)) {
        if (!m_skip_static && m_save_gcode && !_add_gcode_file_to_archive(archive, model, plate_data_list, proFn)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", _add_gcode_file_to_archive failed\n");
            return false;
        }

        // Adds slic3r model config file ("Metadata/Slic3r_PE_model.config").
        // This file contains all the attributes of all ModelObjects and their ModelVolumes (names, parameter overrides).
        // As there is just a single Indexed Triangle Set data stored per ModelObject, offsets of volumes into their respective Indexed Triangle Set data
        // is stored here as well.
        if (!_add_model_config_file_to_archive(archive, model, plate_data_list, objects_data, export_plate_idx, m_save_gcode, m_use_loaded_id)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", _add_model_config_file_to_archive failed\n");
            return false;
        }

        if (!_add_cut_information_file_to_archive(archive, model)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", _add_cut_information_file_to_archive failed\n");
            return false;
        }

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", before add sliced info to 3mf\n");
        if (proFn) {
            proFn(EXPORT_STAGE_ADD_SLICE_INFO, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        // Adds sliced info of plate file ("Metadata/slice_info.config")
        // This file contains all sliced info of all plates
        if (!_add_slice_info_config_file_to_archive(archive, model, plate_data_list, objects_data, *config)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", _add_slice_info_config_file_to_archive failed\n");
            return false;
        }

        if (!_add_assembly_tree_file_to_archive(archive, model)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": failed to store assembly_tree.json";
            return false;
        }
        if (!_add_assembly_steps_json_file_to_archive(archive, model)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": failed to store assembly_step.json";
            return false;
        }
        if (!_add_assembly_model_file_to_archive(archive, model)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": failed to store assembly_model.json";
            return false;
        }

        if (!_add_creality_config_file_to_archive(archive, *config)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", _add_creality_config_file_to_archive failed\n");
            return false;
        }

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", before add auxiliary dir to 3mf\n");
        if (proFn) {
            proFn(EXPORT_STAGE_ADD_AUXILIARIES, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        if (!m_skip_static && !_add_auxiliary_dir_to_archive(archive, model.get_auxiliary_file_temp_path(), temp_data)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", _add_auxiliary_dir_to_archive failed\n");
            return false;
        }

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", before add relation file to 3mf\n");
        if (proFn) {
            proFn(EXPORT_STAGE_ADD_RELATIONS, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        // Adds relationships file ("_rels/.rels").
        // The content of this file is the same for each CrealityPrint 3mf.
        // The relationshis file contains a reference to the geometry file "3D/3dmodel.model", the name was chosen to be compatible with CURA.
        if (!_add_relationships_file_to_archive(archive, {}, {}, {}, temp_data, export_plate_idx)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", _add_relationships_file_to_archive failed\n");
            return false;
        }

        if (!mz_zip_writer_finalize_archive(&archive)) {
            add_error("Unable to finalize the archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to finalize the archive\n");
            return false;
        }

        //BBS progress point
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", finished exporting 3mf\n");
        if (proFn) {
            proFn(EXPORT_STAGE_FINISH, 0, 1, cb_cancel);
            if (cb_cancel)
                return false;
        }

        lock.filename = nullptr;

        return true;
    }

    bool _BBS_3MF_Exporter::_add_file_to_archive(mz_zip_archive& archive, const std::string& path_in_zip, const std::string& src_file_path)
    {
        static std::string const nocomp_exts[] = {".png", ".jpg", ".mp4", ".jpeg", ".zip", ".3mf"};
        auto end = nocomp_exts + sizeof(nocomp_exts) / sizeof(nocomp_exts[0]);
        bool nocomp = std::find_if(nocomp_exts, end, [&path_in_zip](auto & ext) { return boost::algorithm::ends_with(path_in_zip, ext); }) != end;
#if WRITE_ZIP_LANGUAGE_ENCODING
        bool result = mz_zip_writer_add_file(&archive, path_in_zip.c_str(), src_file_path.c_str(), NULL, 0, nocomp ? MZ_NO_COMPRESSION : MZ_DEFAULT_LEVEL);
#else
        std::string native_path = encode_path(path_in_zip.c_str());
        std::string extra = ZipUnicodePathExtraField::encode(path_in_zip, native_path);
        bool result = mz_zip_writer_add_file_ex(&archive, native_path.c_str(), src_file_path.c_str(), NULL, 0, nocomp ? MZ_ZIP_FLAG_ASCII_FILENAME : MZ_DEFAULT_COMPRESSION,
                extra.c_str(), extra.length(), extra.c_str(), extra.length());
#endif
        if (!result) {
            add_error("Unable to add file " + src_file_path + " to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", Unable to add file %1% to archive %2%\n") % src_file_path % path_in_zip;
        } else {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", add file %1% to archive %2%\n") % src_file_path % path_in_zip;
        }
        return result;
    }

    bool _BBS_3MF_Exporter::_add_content_types_file_to_archive(mz_zip_archive& archive, const Model *model)
    {
        std::stringstream stream;
        stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
        stream << "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">\n";
        stream << " <Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>\n";
        stream << " <Default Extension=\"model\" ContentType=\"application/vnd.ms-package.3dmanufacturing-3dmodel+xml\"/>\n";
        stream << " <Default Extension=\"png\" ContentType=\"image/png\"/>\n";
        stream << " <Default Extension=\"gcode\" ContentType=\"text/x.gcode\"/>\n";

        if (model != nullptr && !m_skip_model) {
            std::set<std::string> texture_parts;
            for (const ModelObject *object : model->objects) {
                if (object == nullptr)
                    continue;
                for (size_t volume_index = 0; volume_index < object->volumes.size(); ++volume_index) {
                    const ModelVolume *volume = object->volumes[volume_index];
                    if (volume == nullptr || volume->surface_color_data.source_kind() != SurfaceColorSourceKind::ImageTexture)
                        continue;
                    if (!has_valid_image_texture_payload(*volume)) {
                        add_error("Refusing to save an invalid active ImageTexture payload");
                        return false;
                    }
                    texture_parts.insert(image_texture_part_path(*model, *object, volume_index));
                }
            }
            for (const std::string &texture_part : texture_parts) {
                stream << " <Override PartName=\"/" << xml_escape(texture_part)
                       << "\" ContentType=\"" << MODEL_TEXTURE_CONTENT_TYPE << "\"/>\n";
            }
            for (const ModelObject *object : model->objects) {
                if (object == nullptr)
                    continue;
                for (size_t volume_index = 0; volume_index < object->volumes.size(); ++volume_index) {
                    const ModelVolume *volume = object->volumes[volume_index];
                    if (volume == nullptr || volume->surface_color_data.raw_atlas() == nullptr)
                        continue;
                    if (!has_valid_raw_atlas_payload(*volume)) {
                        add_error("Refusing to save an invalid raw filament atlas payload");
                        return false;
                    }
                    stream << " <Override PartName=\"/"
                           << xml_escape(raw_atlas_part_path(*model, *object, volume_index))
                           << "\" ContentType=\"application/octet-stream\"/>\n";
                }
            }
        }

        stream << "</Types>";

        std::string out = stream.str();

        if (!mz_zip_writer_add_mem(&archive, CONTENT_TYPES_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add content types file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add content types file to archive\n");
            return false;
        }

        return true;
    }

    bool _BBS_3MF_Exporter::_add_thumbnail_file_to_archive(mz_zip_archive& archive, const ThumbnailData& thumbnail_data, const char* local_path, int index, bool generate_small_thumbnail)
    {
        bool res = false;

        size_t png_size = 0;
        void* png_data = tdefl_write_image_to_png_file_in_memory_ex((const void*)thumbnail_data.pixels.data(), thumbnail_data.width, thumbnail_data.height, 4, &png_size, MZ_DEFAULT_COMPRESSION, 1);
        if (png_data != nullptr) {
            std::string thumbnail_name = (boost::format("%1%_%2%.png")%local_path % (index + 1)).str();
            res = mz_zip_writer_add_mem(&archive, thumbnail_name.c_str(), (const void*)png_data, png_size, MZ_NO_COMPRESSION);
            mz_free(png_data);
        }

        if (!res) {
            add_error("Unable to add thumbnail file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add thumbnail file to archive\n");
        }

        if (generate_small_thumbnail && thumbnail_data.is_valid()) {
            //generate small size of thumbnail
            std::vector<unsigned char> small_pixels;
            small_pixels.resize(PLATE_THUMBNAIL_SMALL_WIDTH * PLATE_THUMBNAIL_SMALL_HEIGHT * 4);
            /* step width and step height */
            int sw = thumbnail_data.width / PLATE_THUMBNAIL_SMALL_WIDTH;
            int sh = thumbnail_data.height / PLATE_THUMBNAIL_SMALL_HEIGHT;
            int clampped_width = sw * PLATE_THUMBNAIL_SMALL_WIDTH;
            int clampped_height = sh * PLATE_THUMBNAIL_SMALL_HEIGHT;

            for (int i = 0; i < clampped_height; i += sh) {
                for (int j = 0; j < clampped_width; j += sw) {
                    int r = 0, g = 0, b = 0, a = 0;
                    for (int m = 0; m < sh; m++) {
                        for (int n = 0; n < sw; n++) {
                            r += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 0];
                            g += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 1];
                            b += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 2];
                            a += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 3];
                        }
                    }
                    r = std::clamp(0, r / sw / sh, 255);
                    g = std::clamp(0, g / sw / sh, 255);
                    b = std::clamp(0, b / sw / sh, 255);
                    a = std::clamp(0, a / sw / sh, 255);
                    small_pixels[4 * (i / sw * PLATE_THUMBNAIL_SMALL_WIDTH + j / sh) + 0] = (unsigned char)r;
                    small_pixels[4 * (i / sw * PLATE_THUMBNAIL_SMALL_WIDTH + j / sh) + 1] = (unsigned char)g;
                    small_pixels[4 * (i / sw * PLATE_THUMBNAIL_SMALL_WIDTH + j / sh) + 2] = (unsigned char)b;
                    small_pixels[4 * (i / sw * PLATE_THUMBNAIL_SMALL_WIDTH + j / sh) + 3] = (unsigned char)a;
                    //memcpy((void*)&small_pixels[4*(i / sw * PLATE_THUMBNAIL_SMALL_WIDTH + j / sh)], thumbnail_data.pixels.data() + 4*(i * thumbnail_data.width + j), 4);
                }
            }
            size_t small_png_size = 0;
            void* small_png_data = tdefl_write_image_to_png_file_in_memory_ex((const void*)small_pixels.data(), PLATE_THUMBNAIL_SMALL_WIDTH, PLATE_THUMBNAIL_SMALL_HEIGHT, 4, &small_png_size, MZ_DEFAULT_COMPRESSION, 1);
            if (small_png_data != nullptr) {
                std::string thumbnail_name = (boost::format("%1%_%2%_small.png") % local_path % (index + 1)).str();
                res = mz_zip_writer_add_mem(&archive, thumbnail_name.c_str(), (const void*)small_png_data, small_png_size, MZ_NO_COMPRESSION);
                mz_free(small_png_data);
            }

            if (!res) {
                add_error("Unable to add small thumbnail file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add small thumbnail file to archive\n");
            }
        }

        return res;
    }


/**
 * @brief Adds a upload thumbnail file to the archive for the given object. (the original ThumbnailData size is(512,512), the upload thumbnail size is(256,256))
 *
 * @param[in] archive The zip archive to add the thumbnail to.
 * @param[in] thumbnail_data The thumbnail data to add.
 * @param[in] local_path The local path of the thumbnail file.
 * @param[in] index The index of the thumbnail file (will be part of the filename).
 * @param[in] generate_small_thumbnail If true, a small thumbnail file will be generated and added to the archive.
 *
 * @return true if the thumbnail was added successfully, false otherwise.
 */
    bool _BBS_3MF_Exporter::_add_upload_thumbnail_file_to_archive(mz_zip_archive& archive, const ThumbnailData& thumbnail_data, const char* local_path, int index, bool generate_small_thumbnail)
    {
        bool res = false;

        if (thumbnail_data.is_valid()) 
        {
            //generate small size of thumbnail
            std::vector<unsigned char> upload_pixels;
            upload_pixels.resize(UPLOAD_PLATE_THUMBNAIL_WIDTH * UPLOAD_PLATE_THUMBNAIL_HEIGHT * 4);
            /* step width and step height */
            int sw = thumbnail_data.width / UPLOAD_PLATE_THUMBNAIL_WIDTH;
            int sh = thumbnail_data.height / UPLOAD_PLATE_THUMBNAIL_HEIGHT;
            int clampped_width = sw * UPLOAD_PLATE_THUMBNAIL_WIDTH;
            int clampped_height = sh * UPLOAD_PLATE_THUMBNAIL_HEIGHT;

            for (int i = 0; i < clampped_height; i += sh) {
                for (int j = 0; j < clampped_width; j += sw) {
                    int r = 0, g = 0, b = 0, a = 0;
                    for (int m = 0; m < sh; m++) {
                        for (int n = 0; n < sw; n++) {
                            r += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 0];
                            g += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 1];
                            b += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 2];
                            a += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 3];
                        }
                    }
                    r = std::clamp(0, r / sw / sh, 255);
                    g = std::clamp(0, g / sw / sh, 255);
                    b = std::clamp(0, b / sw / sh, 255);
                    a = std::clamp(0, a / sw / sh, 255);
                    upload_pixels[4 * (i / sw * UPLOAD_PLATE_THUMBNAIL_WIDTH + j / sh) + 0] = (unsigned char)r;
                    upload_pixels[4 * (i / sw * UPLOAD_PLATE_THUMBNAIL_WIDTH + j / sh) + 1] = (unsigned char)g;
                    upload_pixels[4 * (i / sw * UPLOAD_PLATE_THUMBNAIL_WIDTH + j / sh) + 2] = (unsigned char)b;
                    upload_pixels[4 * (i / sw * UPLOAD_PLATE_THUMBNAIL_WIDTH + j / sh) + 3] = (unsigned char)a;
                }
            }
            size_t upload_png_size = 0;
            void* upload_png_data = tdefl_write_image_to_png_file_in_memory_ex((const void*)upload_pixels.data(), UPLOAD_PLATE_THUMBNAIL_WIDTH, UPLOAD_PLATE_THUMBNAIL_HEIGHT, 4, &upload_png_size, MZ_DEFAULT_COMPRESSION, 1);
            if (upload_png_data != nullptr) {
                std::string thumbnail_name = (boost::format("%1%_%2%.png") % local_path % (index + 1)).str();
                res = mz_zip_writer_add_mem(&archive, thumbnail_name.c_str(), (const void*)upload_png_data, upload_png_size, MZ_NO_COMPRESSION);
                mz_free(upload_png_data);
            }

            if (!res) {
                add_error("Unable to add upload thumbnail file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add upload thumbnail file to archive\n");
            }
        }

        if (generate_small_thumbnail && thumbnail_data.is_valid()) {
            //generate small size of thumbnail
            std::vector<unsigned char> small_pixels;
            small_pixels.resize(PLATE_THUMBNAIL_SMALL_WIDTH * PLATE_THUMBNAIL_SMALL_HEIGHT * 4);
            /* step width and step height */
            int sw = thumbnail_data.width / PLATE_THUMBNAIL_SMALL_WIDTH;
            int sh = thumbnail_data.height / PLATE_THUMBNAIL_SMALL_HEIGHT;
            int clampped_width = sw * PLATE_THUMBNAIL_SMALL_WIDTH;
            int clampped_height = sh * PLATE_THUMBNAIL_SMALL_HEIGHT;

            for (int i = 0; i < clampped_height; i += sh) {
                for (int j = 0; j < clampped_width; j += sw) {
                    int r = 0, g = 0, b = 0, a = 0;
                    for (int m = 0; m < sh; m++) {
                        for (int n = 0; n < sw; n++) {
                            r += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 0];
                            g += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 1];
                            b += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 2];
                            a += (int)thumbnail_data.pixels[4 * ((i + m) * thumbnail_data.width + j + n) + 3];
                        }
                    }
                    r = std::clamp(0, r / sw / sh, 255);
                    g = std::clamp(0, g / sw / sh, 255);
                    b = std::clamp(0, b / sw / sh, 255);
                    a = std::clamp(0, a / sw / sh, 255);
                    small_pixels[4 * (i / sw * PLATE_THUMBNAIL_SMALL_WIDTH + j / sh) + 0] = (unsigned char)r;
                    small_pixels[4 * (i / sw * PLATE_THUMBNAIL_SMALL_WIDTH + j / sh) + 1] = (unsigned char)g;
                    small_pixels[4 * (i / sw * PLATE_THUMBNAIL_SMALL_WIDTH + j / sh) + 2] = (unsigned char)b;
                    small_pixels[4 * (i / sw * PLATE_THUMBNAIL_SMALL_WIDTH + j / sh) + 3] = (unsigned char)a;
                }
            }
            size_t small_png_size = 0;
            void* small_png_data = tdefl_write_image_to_png_file_in_memory_ex((const void*)small_pixels.data(), PLATE_THUMBNAIL_SMALL_WIDTH, PLATE_THUMBNAIL_SMALL_HEIGHT, 4, &small_png_size, MZ_DEFAULT_COMPRESSION, 1);
            if (small_png_data != nullptr) {
                std::string thumbnail_name = (boost::format("%1%_%2%_small.png") % local_path % (index + 1)).str();
                res = mz_zip_writer_add_mem(&archive, thumbnail_name.c_str(), (const void*)small_png_data, small_png_size, MZ_NO_COMPRESSION);
                mz_free(small_png_data);
            }

            if (!res) {
                add_error("Unable to add small upload thumbnail file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add small upload thumbnail file to archive\n");
            }
        }

        return res;
    }


    bool _BBS_3MF_Exporter::_add_calibration_file_to_archive(mz_zip_archive& archive, const ThumbnailData& thumbnail_data, int index)
    {
        bool res = false;

        /*size_t png_size = 0;
        void* png_data = tdefl_write_image_to_png_file_in_memory_ex((const void*)thumbnail_data.pixels.data(), thumbnail_data.width, thumbnail_data.height, 4, &png_size, MZ_DEFAULT_COMPRESSION, 1);
        if (png_data != nullptr) {
            std::string thumbnail_name = (boost::format(PATTERN_FILE_FORMAT) % (index + 1)).str();
            res = mz_zip_writer_add_mem(&archive, thumbnail_name.c_str(), (const void*)png_data, png_size, MZ_NO_COMPRESSION);
            mz_free(png_data);
        }

        if (!res) {
            add_error("Unable to add thumbnail file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add thumbnail file to archive\n");
        }*/

        return res;
    }

    bool _BBS_3MF_Exporter::_add_bbox_file_to_archive(mz_zip_archive& archive, const PlateBBoxData& id_bboxes, int index)
    {
        bool res = false;
        nlohmann::json j;
        id_bboxes.to_json(j);
        std::string out = j.dump();

        std::string json_file_name = (boost::format(PATTERN_CONFIG_FILE_FORMAT) % (index + 1)).str();
        if (!mz_zip_writer_add_mem(&archive, json_file_name.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add json file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add json file to archive\n");
            return false;
        }

        return true;
    }

    bool _BBS_3MF_Exporter::_add_relationships_file_to_archive(
        mz_zip_archive &archive, std::string const &from, std::vector<std::string> const &targets, std::vector<std::string> const &types, PackingTemporaryData data, int export_plate_idx) const
    {
        std::stringstream stream;
        stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
        stream << "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">\n";
        if (from.empty()) {
            stream << " <Relationship Target=\"/" << MODEL_FILE << "\" Id=\"rel-1\" Type=\"http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel\"/>\n";

            if (export_plate_idx < 0) {
                //use cover image if have
                if (data._3mf_thumbnail.empty()) {
                    stream << " <Relationship Target=\"/Metadata/plate_1.png"
                               << "\" Id=\"rel-2\" Type=\"http://schemas.openxmlformats.org/package/2006/relationships/metadata/thumbnail\"/>\n";
                } else {
                    stream << " <Relationship Target=\"/" << xml_escape(data._3mf_thumbnail)
                           << "\" Id=\"rel-2\" Type=\"http://schemas.openxmlformats.org/package/2006/relationships/metadata/thumbnail\"/>\n";
                }

                if (data._3mf_printer_thumbnail_middle.empty()) {
                    stream << " <Relationship Target=\"/Metadata/plate_1.png"
                           << "\" Id=\"rel-4\" Type=\"http://schemas.bambulab.com/package/2021/cover-thumbnail-middle\"/>\n";
                } else {
                    stream << " <Relationship Target=\"/" << xml_escape(data._3mf_printer_thumbnail_middle)
                           << "\" Id=\"rel-4\" Type=\"http://schemas.bambulab.com/package/2021/cover-thumbnail-middle\"/>\n";
                }

                if (data._3mf_printer_thumbnail_small.empty()) {
                    stream << "<Relationship Target=\"/Metadata/plate_1_small.png"
                           << "\" Id=\"rel-5\" Type=\"http://schemas.bambulab.com/package/2021/cover-thumbnail-small\"/>\n";
                } else {
                    stream << " <Relationship Target=\"/" << xml_escape(data._3mf_printer_thumbnail_small)
                           << "\" Id=\"rel-5\" Type=\"http://schemas.bambulab.com/package/2021/cover-thumbnail-small\"/>\n";
                }
            }
            else {
                //always use plate thumbnails
                std::string thumbnail_file_str = (boost::format("Metadata/plate_%1%.png") % (export_plate_idx + 1)).str();
                stream << " <Relationship Target=\"/" << xml_escape(thumbnail_file_str)
                    << "\" Id=\"rel-2\" Type=\"http://schemas.openxmlformats.org/package/2006/relationships/metadata/thumbnail\"/>\n";

                thumbnail_file_str = (boost::format("Metadata/plate_%1%.png") % (export_plate_idx + 1)).str();
                stream << " <Relationship Target=\"/" << xml_escape(thumbnail_file_str)
                   << "\" Id=\"rel-4\" Type=\"http://schemas.bambulab.com/package/2021/cover-thumbnail-middle\"/>\n";

                thumbnail_file_str = (boost::format("Metadata/plate_%1%_small.png") % (export_plate_idx + 1)).str();
                stream << " <Relationship Target=\"/" << xml_escape(thumbnail_file_str)
                   << "\" Id=\"rel-5\" Type=\"http://schemas.bambulab.com/package/2021/cover-thumbnail-small\"/>\n";
            }
        }
        else if (targets.empty()) {
            return false;
        }
        else {
            int i = 0;
            for (auto & path : targets) {
                for (auto & type : types)
                    stream << " <Relationship Target=\"/" << xml_escape(path) << "\" Id=\"rel-" << std::to_string(++i) << "\" Type=\"" << type << "\"/>\n";
            }
        }
        stream << "</Relationships>";

        std::string out = stream.str();

        if (!mz_zip_writer_add_mem(&archive, from.empty() ? RELATIONSHIPS_FILE.c_str() : from.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add relationships file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add relationships file to archive\n");
            return false;
        }

        return true;
    }


    static void reset_stream(std::stringstream &stream)
    {
        stream.str("");
        stream.clear();
        // https://en.cppreference.com/w/cpp/types/numeric_limits/max_digits10
        // Conversion of a floating-point value to text and back is exact as long as at least max_digits10 were used (9 for float, 17 for double).
        // It is guaranteed to produce the same floating-point value, even though the intermediate text representation is not exact.
        // The default value of std::stream precision is 6 digits only!
        stream << std::setprecision(std::numeric_limits<float>::max_digits10);
    }

    /*
    * BBS: Production Extension (SplitModel)
    *   save sub model if objects_data is not empty
    *   not collect build items in sub model
    */
    bool _BBS_3MF_Exporter::_add_model_file_to_archive(const std::string& filename, mz_zip_archive& archive, const Model& model, ObjectToObjectDataMap& objects_data, Export3mfProgressFn proFn, BBLProject* project, En3mfType type_3mf) const
    {
        bool sub_model = !objects_data.empty();
        bool write_object = sub_model || !m_split_model;
        bool has_image_texture_resources = false;
        if (write_object && !m_skip_model) {
            const ModelObject *sub_model_object = sub_model ? objects_data.begin()->second.object : nullptr;
            for (const ModelObject *object : model.objects) {
                if (object == nullptr || (sub_model && object != sub_model_object))
                    continue;
                for (const ModelVolume *volume : object->volumes) {
                    if (volume != nullptr && volume->surface_color_data.source_kind() == SurfaceColorSourceKind::ImageTexture) {
                        has_image_texture_resources = true;
                        break;
                    }
                }
                if (has_image_texture_resources)
                    break;
            }
        }

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format(", filename %1%, m_split_model %2%,  sub_model %3%")%filename % m_split_model % sub_model;

#if WRITE_ZIP_LANGUAGE_ENCODING
        auto & zip_filename = filename;
#else
        std::string zip_filename = encode_path(filename.c_str());
        std::string extra = sub_model ? ZipUnicodePathExtraField::encode(filename, zip_filename) : "";
#endif
        mz_zip_writer_staged_context context;
        if (!mz_zip_writer_add_staged_open(&archive, &context, sub_model ? zip_filename.c_str() : MODEL_FILE.c_str(),
            m_zip64 ?
                // Maximum expected and allowed 3MF file size is 16GiB.
                // This switches the ZIP file to a 64bit mode, which adds a tiny bit of overhead to file records.
                (uint64_t(1) << 30) * 16 :
                // Maximum expected 3MF file size is 4GB-1. This is a workaround for interoperability with Windows 10 3D model fixing API, see
                // GH issue #6193.
                (uint64_t(1) << 32) - 1,
#if WRITE_ZIP_LANGUAGE_ENCODING
            nullptr, nullptr, 0, MZ_DEFAULT_LEVEL, nullptr, 0, nullptr, 0)) {
#else
            nullptr, nullptr, 0, MZ_DEFAULT_COMPRESSION, extra.c_str(), extra.length(), extra.c_str(), extra.length())) {
#endif
            add_error("Unable to add model file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add model file to archive\n");
            return false;
        }


        {
            std::stringstream stream;
            reset_stream(stream);
            stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
            stream << "<" << MODEL_TAG << " unit=\"millimeter\" xml:lang=\"en-US\" xmlns=\"http://schemas.microsoft.com/3dmanufacturing/core/2015/02\" xmlns:BambuStudio=\"http://schemas.bambulab.com/package/2021\"";
            if (m_production_ext)
                stream << " xmlns:p=\"http://schemas.microsoft.com/3dmanufacturing/production/2015/06\"";
            if (has_image_texture_resources)
                stream << " xmlns:m=\"" << MATERIALS_NAMESPACE << "\"";
            if (m_production_ext || has_image_texture_resources) {
                stream << " requiredextensions=\"";
                if (m_production_ext)
                    stream << "p";
                if (m_production_ext && has_image_texture_resources)
                    stream << " ";
                if (has_image_texture_resources)
                    stream << "m";
                stream << "\"";
            }
            stream << ">\n";

            std::string origin;
            std::string name;
            std::string user_name;
            std::string user_id;
            std::string design_cover;
            std::string license;
            std::string description;
            std::string copyright;
            std::string rating;
            std::string model_id;
            std::string region_code;
            if (model.design_info) {
                 user_name = model.design_info->Designer;
                 user_id = model.design_info->DesignerUserId;
                 BOOST_LOG_TRIVIAL(trace) << "design_info, save_3mf found designer = " << user_name;
                 BOOST_LOG_TRIVIAL(trace) << "design_info, save_3mf found designer_user_id = " << user_id;
            }

            if (project) {
                model_id    = project->project_model_id;
                region_code = project->project_country_code;
            }

            if (model.model_info) {
                design_cover = model.model_info->cover_file;
                license      = model.model_info->license;
                description  = model.model_info->description;
                copyright    = model.model_info->copyright;
                name         = model.model_info->model_name;
                origin       = model.model_info->origin;
                BOOST_LOG_TRIVIAL(trace) << "design_info, save_3mf found designer_cover = " << design_cover;
            }
            // remember to use metadata_item_map to store metadata info
            std::map<std::string, std::string> metadata_item_map;
            if (!sub_model) {
                // update metadat_items
                if (model.model_info && model.model_info.get()) {
                    metadata_item_map = model.model_info.get()->metadata_items;
                }

                metadata_item_map[BBL_MODEL_NAME_TAG]           = xml_escape(name);
                metadata_item_map[BBL_ORIGIN_TAG]               = xml_escape(origin);
                metadata_item_map[BBL_DESIGNER_TAG]             = xml_escape(user_name);
                metadata_item_map[BBL_DESIGNER_USER_ID_TAG]     = user_id;
                metadata_item_map[BBL_DESIGNER_COVER_FILE_TAG]  = xml_escape(design_cover);
                metadata_item_map[BBL_DESCRIPTION_TAG]          = xml_escape(description);
                metadata_item_map[BBL_COPYRIGHT_NORMATIVE_TAG]  = xml_escape(copyright);
                metadata_item_map[BBL_LICENSE_TAG]              = xml_escape(license);

                /* save model info */
                if (!model_id.empty()) {
                    metadata_item_map[BBL_MODEL_ID_TAG] = model_id;
                    metadata_item_map[BBL_REGION_TAG]   = region_code;
                }

                std::string date = Slic3r::Utils::utc_timestamp(Slic3r::Utils::get_current_time_utc());
                // keep only the date part of the string
                date = date.substr(0, 10);
                metadata_item_map[BBL_CREATION_DATE_TAG] = date;
                metadata_item_map[BBL_MODIFICATION_TAG]  = date;
                //Only BambuStudio will check the major version of the 3MF file
                std::string application_tag;
                switch (type_3mf) {
                case Slic3r::En3mfType::From_Creality: {
                    application_tag = (boost::format("%1% V%2% %3%") % "Creality_Print" % CREALITYPRINT_VERSION % PROJECT_VERSION_EXTRA).str();
                    break;
                }
                case Slic3r::En3mfType::From_Orca: {
                    application_tag = (boost::format("%1%-%2%") % "OrcaSlicer" % COMATIBLE_ORCA_3MF_VERSION).str();
                    break;
                }
                case Slic3r::En3mfType::From_BBS: {
                    application_tag = (boost::format("%1%-%2%") % "BambuStudio" % COMATIBLE_BAMBU_3MF_VERSION).str();
                    break;
                }
                default: break;
                }
                metadata_item_map[BBL_APPLICATION_TAG] = application_tag;
            }
            metadata_item_map[BBS_3MF_VERSION] = std::to_string(VERSION_BBS_3MF);

            if (!model.mk_name.empty()) {
                metadata_item_map[BBL_MAKERLAB_TAG] = xml_escape(model.mk_name);
                BOOST_LOG_TRIVIAL(info) << "saved mk_name " << model.mk_name;
            }
            if (!model.mk_version.empty()) {
                metadata_item_map[BBL_MAKERLAB_VERSION_TAG] = xml_escape(model.mk_version);
                BOOST_LOG_TRIVIAL(info) << "saved mk_version " << model.mk_version;
            }
            if (!model.md_name.empty()) {
                for (unsigned int i = 0; i < model.md_name.size(); i++)
                {
                    BOOST_LOG_TRIVIAL(info) << boost::format("saved metadata_name %1%, metadata_value %2%") %model.md_name[i] %model.md_value[i];
                    metadata_item_map[model.md_name[i]] = xml_escape(model.md_value[i]);
                }
            }

            // store metadata info
            for (auto item : metadata_item_map) {
                BOOST_LOG_TRIVIAL(info) << "bbs_3mf: save key= " << item.first << ", value = " << item.second;
                stream << " <" << METADATA_TAG << " name=\"" << item.first << "\">"
                       << xml_escape(item.second) << "</" << METADATA_TAG << ">\n";
            }

            stream << " <" << RESOURCES_TAG << ">\n";
            std::string buf = stream.str();
            if (! buf.empty() && ! mz_zip_writer_add_staged_data(&context, buf.data(), buf.size())) {
                add_error("Unable to add model file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add model file to archive\n");
                return false;
            }
        }

        // Instance transformations, indexed by the 3MF object ID (which is a linear serialization of all instances of all ModelObjects).
        BuildItemsList build_items;

        // The object_id here is a one based identifier of the first instance of a ModelObject in the 3MF file, where
        // all the object instances of all ModelObjects are stored and indexed in a 1 based linear fashion.
        // Therefore the list of object_ids here may not be continuous.
        unsigned int object_id = 1;
        unsigned int object_index = 0;
        unsigned int next_texture_resource_id = 1000000000u;

        bool cb_cancel = false;
        std::vector<std::string> object_paths;
        // if (!m_skip_model) {
            for (ModelObject* obj : model.objects) {
                if (sub_model && obj != objects_data.begin()->second.object) continue;

                if (proFn) {
                    proFn(EXPORT_STAGE_ADD_MODELS, object_index++, model.objects.size(), cb_cancel);
                    if (cb_cancel)
                        return false;
                }

                if (obj == nullptr)
                    continue;

                // Index of an object in the 3MF file corresponding to the 1st instance of a ModelObject.
                ObjectToObjectDataMap::iterator object_it = objects_data.begin();

                if (!sub_model) {
                    // For backup, use backup id as object id
                    int backup_id = const_cast<Model&>(model).get_object_backup_id(*obj);
                    if (m_from_backup_save) object_id = backup_id;
                    object_it = objects_data.insert({obj, {obj, backup_id} }).first;
                    auto & object_data = object_it->second;

                    if (m_split_model) {
                        auto filename = boost::format("3D/Objects/object_%d.model") % backup_id;
                        object_data.sub_path = "/" + filename.str();
                        object_paths.push_back(filename.str());
                    }

                    auto &volumes_objectID = object_data.volumes_objectID;
                    unsigned int volume_id = object_id, volume_count = 0;
                    for (ModelVolume *volume : obj->volumes) {
                        if (volume == nullptr)
                            continue;
                        volume_count++;
                        if (m_share_mesh) {
                            auto iter = m_shared_meshes.find(volume->mesh_ptr().get());
                            if (iter != m_shared_meshes.end())
                            {
                                const ModelVolume* shared_volume = iter->second.second;
                                if ((shared_volume->supported_facets.equals(volume->supported_facets))
                                    && (shared_volume->seam_facets.equals(volume->seam_facets))
                                    && (shared_volume->mmu_segmentation_facets.equals(volume->mmu_segmentation_facets))
                                    && (shared_volume->surface_color_data.equals(volume->surface_color_data))
                                    && (shared_volume->fuzzy_skin_facets.equals(volume->fuzzy_skin_facets)))
                                {
                                    auto data = iter->second.first;
                                    const_cast<_BBS_3MF_Exporter *>(this)->m_volume_paths.insert({volume, {data->sub_path, data->volumes_objectID.find(iter->second.second)->second}});
                                    volumes_objectID.insert({volume, 0});
                                    object_data.share_mesh = true;
                                    continue;
                                }
                            }
                            const_cast<_BBS_3MF_Exporter *>(this)->m_shared_meshes.insert({volume->mesh_ptr().get(), {&object_data, volume}});
                        }
                        if (m_from_backup_save)
                            volume_id = (volume_count << 16 | backup_id);
                        volumes_objectID.insert({volume, volume_id});
                        volume_id++;
                    }

                    if (!m_from_backup_save) object_id = volume_id;
                    object_data.object_id = object_id;
                }

                if (write_object) {
                    auto &texture_resources = object_it->second.volume_texture_resources;
                    texture_resources.clear();
                    for (size_t volume_index = 0; volume_index < obj->volumes.size(); ++volume_index) {
                        const ModelVolume *volume = obj->volumes[volume_index];
                        if (volume == nullptr || volume->surface_color_data.source_kind() != SurfaceColorSourceKind::ImageTexture)
                            continue;
                        if (!has_valid_image_texture_payload(*volume)) {
                            add_error("Refusing to save an invalid active ImageTexture payload");
                            return false;
                        }

                        const auto volume_id_it = object_it->second.volumes_objectID.find(volume);
                        if (volume_id_it == object_it->second.volumes_objectID.end()) {
                            add_error("Unable to assign a standard 3MF texture to its volume resource");
                            return false;
                        }
                        if (m_share_mesh && volume_id_it->second == 0)
                            continue;
                        if (next_texture_resource_id > unsigned(std::numeric_limits<int>::max()) - 2u) {
                            add_error("Exhausted standard 3MF texture resource identifiers");
                            return false;
                        }

                        const ImageTextureData &texture = *volume->surface_color_data.image_texture();
                        ThreeMfExportTextureResource resource;
                        resource.texture_id = int(next_texture_resource_id++);
                        resource.texture_group_id = int(next_texture_resource_id++);
                        resource.texture_part_path = image_texture_part_path(model, *obj, volume_index);
                        resource.triangle_texcoord_starts.assign(
                            texture.triangle_uvs.size(), std::numeric_limits<uint32_t>::max());

                        uint32_t next_coord = 0;
                        for (size_t triangle_idx = 0; triangle_idx < texture.triangle_uvs.size(); ++triangle_idx) {
                            if (texture.triangle_uvs[triangle_idx].valid == 0)
                                continue;
                            if (next_coord > std::numeric_limits<uint32_t>::max() - 3u) {
                                add_error("Too many standard 3MF texture coordinates");
                                return false;
                            }
                            resource.triangle_texcoord_starts[triangle_idx] = next_coord;
                            next_coord += 3u;
                        }
                        texture_resources.emplace(volume, std::move(resource));
                    }
                }

                if (m_skip_model) continue;

                if (write_object) {
                    if (!object_it->second.volume_texture_resources.empty()) {
                        std::stringstream resource_stream;
                        reset_stream(resource_stream);
                        for (size_t volume_index = 0; volume_index < obj->volumes.size(); ++volume_index) {
                            const ModelVolume *volume = obj->volumes[volume_index];
                            if (volume == nullptr)
                                continue;
                            const auto resource_it = object_it->second.volume_texture_resources.find(volume);
                            if (resource_it == object_it->second.volume_texture_resources.end())
                                continue;

                            const ThreeMfExportTextureResource &resource = resource_it->second;
                            const ImageTextureData &texture = *volume->surface_color_data.image_texture();
                            resource_stream << "  <" << TEXTURE_2D_TAG
                                            << " " << ID_ATTR << "=\"" << resource.texture_id << "\""
                                            << " " << PATH_ATTR << "=\"/" << xml_escape(resource.texture_part_path) << "\""
                                            << " " << CONTENTTYPE_ATTR << "=\"image/png\""
                                            << " " << TILESTYLEU_ATTR << "=\"" << format_3mf_texture_address_mode(texture.sampling.address_u) << "\""
                                            << " " << TILESTYLEV_ATTR << "=\"" << format_3mf_texture_address_mode(texture.sampling.address_v) << "\""
                                            << " " << FILTER_ATTR << "=\"" << format_3mf_texture_filter_mode(texture.sampling.filter) << "\"/>\n";
                            resource_stream << "  <" << TEXTURE_2D_GROUP_TAG
                                            << " " << ID_ATTR << "=\"" << resource.texture_group_id << "\""
                                            << " " << TEXID_ATTR << "=\"" << resource.texture_id << "\">\n";

                            for (size_t triangle_idx = 0; triangle_idx < texture.triangle_uvs.size(); ++triangle_idx) {
                                if (texture.triangle_uvs[triangle_idx].valid == 0)
                                    continue;
                                for (const Vec2f &uv : texture.triangle_uvs[triangle_idx].uv) {
                                    const float standard_v = texture.sampling.uv_origin == SurfaceUvOrigin::TopLeft ?
                                        1.f - uv.y() : uv.y();
                                    resource_stream << "   <" << TEX2COORD_TAG
                                                    << " " << U_ATTR << "=\"" << uv.x() << "\""
                                                    << " " << V_ATTR << "=\"" << standard_v << "\"/>\n";
                                }
                            }
                            resource_stream << "  </" << TEXTURE_2D_GROUP_TAG << ">\n";
                        }

                        const std::string resource_xml = resource_stream.str();
                        if (!resource_xml.empty() &&
                            !mz_zip_writer_add_staged_data(&context, resource_xml.data(), resource_xml.size())) {
                            add_error("Unable to add standard 3MF texture resources to model file");
                            return false;
                        }
                    }

                    // Store geometry of all ModelVolumes contained in a single ModelObject into a single 3MF indexed triangle set object.
                    // object_it->second.volumes_objectID will contain the offsets of the ModelVolumes in that single indexed triangle set.
                    // object_id will be increased to point to the 1st instance of the next ModelObject.
                    if (!_add_object_to_model_stream(context, object_it->second)) {
                        add_error("Unable to add object to archive");
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add object to archive\n");
                        return false;
                    }
                }

                if (sub_model) break;

                unsigned int count = 0;
                for (const ModelInstance* instance : obj->instances) {
                    Transform3d t = instance->get_matrix();
                    // instance_id is just a 1 indexed index in build_items.
                    //assert(m_skip_static || curr_id == build_items.size() + 1);
                    build_items.emplace_back("", object_it->second.object_id, t, instance->printable, instance->auto_drop);
                    count++;
                }

                if (!m_from_backup_save) object_id++;
            }
        // }

        {
            std::stringstream stream;
            reset_stream(stream);

            if (!m_skip_model && !sub_model) {
                for (auto object : model.objects) {
                    auto &data = objects_data[object];
                    _add_object_components_to_stream(stream, data);
                }
            }

            stream << " </" << RESOURCES_TAG << ">\n";

            // Store the transformations of all the ModelInstances of all ModelObjects, indexed in a linear fashion.
            if (!_add_build_to_model_stream(stream, build_items)) {
                add_error("Unable to add build to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add build to archive\n");
                return false;
            }

            stream << "</" << MODEL_TAG << ">\n";

            std::string buf = stream.str();

            if ((! buf.empty() && ! mz_zip_writer_add_staged_data(&context, buf.data(), buf.size())) ||
                ! mz_zip_writer_add_staged_finish(&context)) {
                add_error("Unable to add model file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add model file to archive\n");
                return false;
            }
        }

        if (m_skip_model)
            return true;

        if (write_object) {
            std::set<std::string> texture_targets;
            for (const auto &object_entry : objects_data) {
                const ObjectData &object_data = object_entry.second;
                if (sub_model && object_data.object != objects_data.begin()->second.object)
                    continue;
                for (const auto &texture_entry : object_data.volume_texture_resources) {
                    const ModelVolume *volume = texture_entry.first;
                    const ThreeMfExportTextureResource &resource = texture_entry.second;
                    if (volume == nullptr || resource.texture_part_path.empty() ||
                        !texture_targets.insert(resource.texture_part_path).second)
                        continue;
                    if (!has_valid_image_texture_payload(*volume)) {
                        add_error("Refusing to encode an invalid active ImageTexture payload");
                        return false;
                    }

                    const ImageTextureData &texture = *volume->surface_color_data.image_texture();
                    size_t png_size = 0;
                    // RgbaRaster is stored top-row first, matching PNG row order.
                    // Origin conversion belongs solely to the exported UV coordinates.
                    void *png_data = tdefl_write_image_to_png_file_in_memory_ex(
                        texture.image.pixels_rgba.data(), int(texture.image.width), int(texture.image.height),
                        4, &png_size, MZ_DEFAULT_COMPRESSION, 0);
                    if (png_data == nullptr || png_size == 0) {
                        if (png_data != nullptr)
                            mz_free(png_data);
                        add_error("Unable to encode standard 3MF ImageTexture PNG");
                        return false;
                    }

                    const bool added = mz_zip_writer_add_mem(&archive, resource.texture_part_path.c_str(),
                                                              png_data, png_size, MZ_NO_COMPRESSION) != 0;
                    mz_free(png_data);
                    if (!added) {
                        add_error("Unable to add standard 3MF ImageTexture PNG to archive");
                        return false;
                    }
                }
            }

            std::set<std::string> raw_targets;
            for (const auto &object_entry : objects_data) {
                const ModelObject *object = object_entry.second.object;
                if (object == nullptr || (sub_model && object != objects_data.begin()->second.object))
                    continue;
                for (size_t volume_index = 0; volume_index < object->volumes.size(); ++volume_index) {
                    const ModelVolume *volume = object->volumes[volume_index];
                    if (volume == nullptr || volume->surface_color_data.raw_atlas() == nullptr)
                        continue;
                    const std::string path = raw_atlas_part_path(model, *object, volume_index);
                    if (!raw_targets.insert(path).second)
                        continue;
                    std::vector<uint8_t> encoded;
                    if (!has_valid_raw_atlas_payload(*volume) ||
                        !encode_projected_raw_atlas(*volume->surface_color_data.raw_atlas(), encoded) ||
                        !mz_zip_writer_add_mem(&archive, path.c_str(), encoded.data(), encoded.size(), MZ_DEFAULT_COMPRESSION)) {
                        add_error("Unable to add raw filament atlas to 3MF archive");
                        return false;
                    }
                }
            }

            if (!texture_targets.empty()) {
                std::vector<std::string> targets(texture_targets.begin(), texture_targets.end());
                const std::string model_part_path = sub_model ? filename : MODEL_FILE;
                if (!_add_relationships_file_to_archive(archive,
                                                        model_relationships_part_path(model_part_path),
                                                        targets, {MODEL_TEXTURE_REL_TYPE}))
                    return false;
            }
            return true;
        }

        // write model rels
        if (!object_paths.empty() &&
            !_add_relationships_file_to_archive(archive, MODEL_RELS_FILE, object_paths,
                                                {"http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"}))
            return false;

        if (!m_from_backup_save) {
            boost::mutex mutex;
            std::atomic_bool split_models_ok { true };
            tbb::parallel_for(tbb::blocked_range<size_t>(0, objects_data.size(), 1), [this, &mutex, &split_models_ok, &model, objects = model.objects, &objects_data, &object_paths, main = &archive, project](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i < range.end(); ++i) {
                    if (!split_models_ok.load(std::memory_order_relaxed))
                        continue;
                    auto iter = objects_data.find(objects[i]);
                    if (iter == objects_data.end() || i >= object_paths.size()) {
                        split_models_ok.store(false, std::memory_order_relaxed);
                        continue;
                    }
                    ObjectToObjectDataMap objects_data2;
                    objects_data2.insert(*iter);
                    mz_zip_archive sub_archive;
                    mz_zip_zero_struct(&sub_archive);
                    if (!mz_zip_writer_init_heap(&sub_archive, 0, 1024 * 1024)) {
                        split_models_ok.store(false, std::memory_order_relaxed);
                        continue;
                    }
                    CNumericLocalesSetter locales_setter;
                    if (!_add_model_file_to_archive(object_paths[i], sub_archive, model, objects_data2, nullptr, project)) {
                        mz_zip_writer_end(&sub_archive);
                        split_models_ok.store(false, std::memory_order_relaxed);
                        continue;
                    }
                    iter->second = objects_data2.begin()->second;

                    void *buffer = nullptr;
                    size_t buffer_size = 0;
                    if (!mz_zip_writer_finalize_heap_archive(&sub_archive, &buffer, &buffer_size)) {
                        mz_zip_writer_end(&sub_archive);
                        split_models_ok.store(false, std::memory_order_relaxed);
                        continue;
                    }
                    mz_zip_writer_end(&sub_archive);
                    mz_zip_zero_struct(&sub_archive);
                    if (!mz_zip_reader_init_mem(&sub_archive, buffer, buffer_size, 0)) {
                        mz_free(buffer);
                        split_models_ok.store(false, std::memory_order_relaxed);
                        continue;
                    }
                    bool added = mz_zip_reader_get_num_files(&sub_archive) > 0;
                    {
                        boost::unique_lock l(mutex);
                        const mz_uint entry_count = mz_zip_reader_get_num_files(&sub_archive);
                        for (mz_uint entry_index = 0; added && entry_index < entry_count; ++entry_index)
                            added = mz_zip_writer_add_from_zip_reader(main, &sub_archive, entry_index) != 0;
                    }
                    mz_zip_reader_end(&sub_archive);
                    mz_free(buffer);
                    if (!added)
                        split_models_ok.store(false, std::memory_order_relaxed);
                }
            });
            if (!split_models_ok.load(std::memory_order_relaxed)) {
                add_error("Unable to add one or more split model files to archive");
                return false;
            }
        }

        return true;
    }

    bool _BBS_3MF_Exporter::_add_object_to_model_stream(mz_zip_writer_staged_context &context, ObjectData const &object_data) const
    {
        // backup: make _add_mesh_to_object_stream() reusable
        auto flush = [this, &context](std::string & buf, bool force = false) {
            if ((force && !buf.empty()) || buf.size() >= 65536 * 16) {
                if (!mz_zip_writer_add_staged_data(&context, buf.data(), buf.size())) {
                    add_error("Error during writing or compression");
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Error during writing or compression\n");
                    return false;
                }
                buf.clear();
            }
            return true;
        };
        if (!_add_mesh_to_object_stream(flush, object_data)) {
            add_error("Unable to add mesh to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add mesh to archive\n");
            return false;
        }

        // Move all components to main model
        //_add_object_components_to_stream(stream, object_data);

        return true;
    }

    void _BBS_3MF_Exporter::_add_object_components_to_stream(std::stringstream &stream, ObjectData const &object_data) const
    {
        auto &       object = *object_data.object;

        stream << "  <" << OBJECT_TAG << " id=\"" << object_data.object_id;
        if (m_production_ext)
            stream << "\" " << PUUID_ATTR << "=\"" << hex_wrap<boost::uint32_t>{(boost::uint32_t)object_data.backup_id}
                    << (object_data.share_mesh ? OBJECT_UUID_SUFFIX2 : OBJECT_UUID_SUFFIX);
        stream << "\" type=\"model\">\n";

        stream << "   <" << COMPONENTS_TAG << ">\n";

        for (unsigned int index = 0; index < object.volumes.size(); index ++) {
            ModelVolume *volume    = object.volumes[index];
            unsigned int volume_id = object_data.volumes_objectID.find(volume)->second;
            auto * ppath = &object_data.sub_path;
            auto iter = m_volume_paths.find(volume);
            if (iter != m_volume_paths.end()) {
                ppath = &iter->second.first;
                volume_id = iter->second.second;
            }
            //add the transform of the volume
            if (ppath->empty())
                stream << "    <" << COMPONENT_TAG << " objectid=\"" << volume_id;
            else
                stream << "    <" << COMPONENT_TAG << " p:path=\"" << xml_escape(*ppath) << "\" objectid=\"" << volume_id; // << "\"/>\n";
            if (m_production_ext)
                stream << "\" " << PUUID_ATTR << "=\"" << hex_wrap<boost::uint32_t>{(boost::uint32_t) (index + (object_data.backup_id << 16))} << COMPONENT_UUID_SUFFIX;
            const Transform3d &transf = volume->get_matrix();
            stream << "\" " << TRANSFORM_ATTR << "=\"";
            for (unsigned c = 0; c < 4; ++c) {
                for (unsigned r = 0; r < 3; ++r) {
                    stream << transf(r, c);
                    if (r != 2 || c != 3)
                        stream << " ";
                }
            }
            stream << "\"/>\n";
        }

        stream << "   </" << COMPONENTS_TAG << ">\n";

        stream << "  </" << OBJECT_TAG << ">\n";
    }

#if EXPORT_3MF_USE_SPIRIT_KARMA_FP
    template <typename Num>
    struct coordinate_policy_fixed : boost::spirit::karma::real_policies<Num>
    {
        static int floatfield(Num n) { return fmtflags::fixed; }
        // Number of decimal digits to maintain float accuracy when storing into a text file and parsing back.
        static unsigned precision(Num /* n */) { return std::numeric_limits<Num>::max_digits10 + 1; }
        // No trailing zeros, thus for fmtflags::fixed usually much less than max_digits10 decimal numbers will be produced.
        static bool trailing_zeros(Num /* n */) { return false; }
    };
    template <typename Num>
    struct coordinate_policy_scientific : coordinate_policy_fixed<Num>
    {
        static int floatfield(Num n) { return fmtflags::scientific; }
    };
    // Define a new generator type based on the new coordinate policy.
    using coordinate_type_fixed      = boost::spirit::karma::real_generator<float, coordinate_policy_fixed<float>>;
    using coordinate_type_scientific = boost::spirit::karma::real_generator<float, coordinate_policy_scientific<float>>;
#endif // EXPORT_3MF_USE_SPIRIT_KARMA_FP

    //BBS: change volume to seperate objects
    bool _BBS_3MF_Exporter::_add_mesh_to_object_stream(std::function<bool(std::string &, bool)> const &flush, ObjectData const &object_data) const
    {
        std::string output_buffer;

#if 0
        auto flush = [this, &output_buffer, &context](bool force = false) {
            if ((force && ! output_buffer.empty()) || output_buffer.size() >= 65536 * 16) {
                if (! mz_zip_writer_add_staged_data(&context, output_buffer.data(), output_buffer.size())) {
                    add_error("Error during writing or compression");
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Error during writing or compression\n");
                    return false;
                }
                output_buffer.clear();
            }
            return true;
        };
#endif

        /*output_buffer += "   <";
        output_buffer += MESH_TAG;
        output_buffer += ">\n    <";
        output_buffer += VERTICES_TAG;
        output_buffer += ">\n";*/

        auto format_coordinate = [](float f, char *buf) -> char* {
            assert(is_decimal_separator_point());
#if EXPORT_3MF_USE_SPIRIT_KARMA_FP
            // Slightly faster than sprintf("%.9g"), but there is an issue with the karma floating point formatter,
            // https://github.com/boostorg/spirit/pull/586
            // where the exported string is one digit shorter than it should be to guarantee lossless round trip.
            // The code is left here for the ocasion boost guys improve.
            coordinate_type_fixed      const coordinate_fixed      = coordinate_type_fixed();
            coordinate_type_scientific const coordinate_scientific = coordinate_type_scientific();
            // Format "f" in a fixed format.
            char *ptr = buf;
            boost::spirit::karma::generate(ptr, coordinate_fixed, f);
            // Format "f" in a scientific format.
            char *ptr2 = ptr;
            boost::spirit::karma::generate(ptr2, coordinate_scientific, f);
            // Return end of the shorter string.
            auto len2 = ptr2 - ptr;
            if (ptr - buf > len2) {
                // Move the shorter scientific form to the front.
                memcpy(buf, ptr, len2);
                ptr = buf + len2;
            }
            // Return pointer to the end.
            return ptr;
#else
            // Round-trippable float, shortest possible.
            return buf + sprintf(buf, "%.9g", f);
#endif
        };

        auto const & object = *object_data.object;

        char buf[256];
        unsigned int vertices_count = 0;
        //unsigned int triangles_count = 0;
        for (unsigned int index = 0; index < object.volumes.size(); index++) {
            ModelVolume *volume = object.volumes[index];
            if (volume == nullptr)
                continue;

            int volume_id = object_data.volumes_objectID.find(volume)->second;
            if (m_share_mesh && volume_id == 0)
                continue;

			//if (!volume->mesh().stats().repaired())
			//	throw Slic3r::FileIOError("store_3mf() requires repair()");

            const indexed_triangle_set &its = volume->mesh().its;
            if (its.vertices.empty()) {
                add_error("Found invalid mesh");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Found invalid mesh\n");
                return false;
            }

            std::string type = (volume->type() == ModelVolumeType::MODEL_PART)?"model":"other";

            output_buffer += "  <";
            output_buffer += OBJECT_TAG;
            output_buffer += " id=\"";
            output_buffer += std::to_string(volume_id);
            if (m_production_ext) {
                std::stringstream stream;
                reset_stream(stream);
                stream << "\" " << PUUID_ATTR << "=\"" << hex_wrap<boost::uint32_t>{(boost::uint32_t) (index + (object_data.backup_id << 16))} << SUB_OBJECT_UUID_SUFFIX;
                //output_buffer += "\" ";
                //output_buffer += PUUID_ATTR;
                //output_buffer += "=\"";
                //output_buffer += std::to_string(hex_wrap<boost::uint32_t>{(boost::uint32_t)backup_id});
                //output_buffer += OBJECT_UUID_SUFFIX;
                output_buffer += stream.str();
            }
            output_buffer += "\" type=\"";
            output_buffer += type;
            output_buffer += "\">\n";
            output_buffer += "   <";
            output_buffer += MESH_TAG;
            output_buffer += ">\n    <";
            output_buffer += VERTICES_TAG;
            output_buffer += ">\n";

            vertices_count += (int)its.vertices.size();

            for (size_t i = 0; i < its.vertices.size(); ++i) {
                //don't save the volume's matrix into vertex data
                //add the shared mesh logic
                //Vec3f v = (matrix * its.vertices[i].cast<double>()).cast<float>();
                Vec3f v = its.vertices[i];
                char* ptr = buf;
                boost::spirit::karma::generate(ptr, boost::spirit::lit("     <") << VERTEX_TAG << " x=\"");
                ptr = format_coordinate(v.x(), ptr);
                boost::spirit::karma::generate(ptr, "\" y=\"");
                ptr = format_coordinate(v.y(), ptr);
                boost::spirit::karma::generate(ptr, "\" z=\"");
                ptr = format_coordinate(v.z(), ptr);
                boost::spirit::karma::generate(ptr, "\"/>\n");
                *ptr = '\0';
                output_buffer += buf;
                if (!flush(output_buffer, false))
                    return false;
            }
        //}

            output_buffer += "    </";
            output_buffer += VERTICES_TAG;
            output_buffer += ">\n    <";
            output_buffer += TRIANGLES_TAG;
            output_buffer += ">\n";

        //for (ModelVolume* volume : object.volumes) {
        //    if (volume == nullptr)
        //        continue;

            //BBS: as we stored matrix seperately, not multiplied into vertex
            //we don't need to consider this left hand case specially
            //bool is_left_handed = volume->is_left_handed();
            bool is_left_handed = false;
            //VolumeToOffsetsMap::iterator volume_it = volumes_objectID.find(volume);
            //assert(volume_it != volumes_objectID.end());

            //const indexed_triangle_set &its = volume->mesh().its;

            // updates triangle offsets
            //unsigned int first_triangle_id = triangles_count;
            //triangles_count += (int)its.indices.size();
            //unsigned int last_triangle_id = triangles_count - 1;

            // Only the explicitly active RGBA-facet source is represented by the
            // ImageMap extension attribute. Other surface source kinds keep their
            // own persistence path and must not be inferred from non-empty data.
            const RgbaFacetsData *texture_mapping_facets = volume->surface_color_data.rgba_facets();
            if (texture_mapping_facets != nullptr &&
                volume->surface_color_data.validate_for_mesh(its) != SurfaceColorValidationStatus::Valid)
                texture_mapping_facets = nullptr;
            const auto image_resource_it = object_data.volume_texture_resources.find(volume);
            const ThreeMfExportTextureResource *image_resource =
                image_resource_it == object_data.volume_texture_resources.end() ? nullptr : &image_resource_it->second;

            for (int i = 0; i < int(its.indices.size()); ++ i) {
                {
                    const Vec3i32 &idx = its.indices[i];
                    char *ptr = buf;
                    boost::spirit::karma::generate(ptr, boost::spirit::lit("     <") << TRIANGLE_TAG <<
                        " v1=\"" << boost::spirit::int_ <<
                        "\" v2=\"" << boost::spirit::int_ <<
                        "\" v3=\"" << boost::spirit::int_ << "\"",
                        idx[is_left_handed ? 2 : 0],
                        idx[1],
                        idx[is_left_handed ? 0 : 2]);
                    *ptr = '\0';
                    output_buffer += buf;
                }

                std::string custom_supports_data_string = volume->supported_facets.get_triangle_as_string(i);
                if (! custom_supports_data_string.empty()) {
                    output_buffer += " ";
                    output_buffer += CUSTOM_SUPPORTS_ATTR;
                    output_buffer += "=\"";
                    output_buffer += custom_supports_data_string;
                    output_buffer += "\"";
                }

                std::string custom_seam_data_string = volume->seam_facets.get_triangle_as_string(i);
                if (! custom_seam_data_string.empty()) {
                    output_buffer += " ";
                    output_buffer += CUSTOM_SEAM_ATTR;
                    output_buffer += "=\"";
                    output_buffer += custom_seam_data_string;
                    output_buffer += "\"";
                }

                std::string mmu_painting_data_string = volume->mmu_segmentation_facets.get_triangle_as_string(i);
                if (! mmu_painting_data_string.empty()) {
                    output_buffer += " ";
                    output_buffer += MMU_SEGMENTATION_ATTR;
                    output_buffer += "=\"";
                    output_buffer += mmu_painting_data_string;
                    output_buffer += "\"";
                }

                if (texture_mapping_facets != nullptr) {
                    const std::string texture_mapping_color_data =
                        encode_validated_rgba_facets_3mf_triangle(*texture_mapping_facets, int32_t(i));
                    if (!texture_mapping_color_data.empty()) {
                        output_buffer += " ";
                        output_buffer += TEXTURE_MAPPING_COLOR_ATTR;
                        output_buffer += "=\"";
                        output_buffer += xml_escape(texture_mapping_color_data);
                        output_buffer += "\"";
                    }
                }

                if (image_resource != nullptr && size_t(i) < image_resource->triangle_texcoord_starts.size()) {
                    const uint32_t coord = image_resource->triangle_texcoord_starts[size_t(i)];
                    if (coord != std::numeric_limits<uint32_t>::max()) {
                        output_buffer += " ";
                        output_buffer += PID_ATTR;
                        output_buffer += "=\"" + std::to_string(image_resource->texture_group_id) + "\"";
                        output_buffer += " ";
                        output_buffer += P1_ATTR;
                        output_buffer += "=\"" + std::to_string(coord) + "\"";
                        output_buffer += " ";
                        output_buffer += P2_ATTR;
                        output_buffer += "=\"" + std::to_string(coord + 1u) + "\"";
                        output_buffer += " ";
                        output_buffer += P3_ATTR;
                        output_buffer += "=\"" + std::to_string(coord + 2u) + "\"";
                    }
                }

                std::string fuzzy_skin_painting_data_string = volume->fuzzy_skin_facets.get_triangle_as_string(i);
                if (!fuzzy_skin_painting_data_string.empty()) {
                    output_buffer += " ";
                    output_buffer += CUSTOM_FUZZY_SKIN_ATTR;
                    output_buffer += "=\"";
                    output_buffer += fuzzy_skin_painting_data_string;
                    output_buffer += "\"";
                }

                // BBS
                if (i < its.properties.size()) {
                    std::string prop_str = its.properties[i].to_string();
                    if (!prop_str.empty()) {
                        output_buffer += " ";
                        output_buffer += FACE_PROPERTY_ATTR;
                        output_buffer += "=\"";
                        output_buffer += prop_str;
                        output_buffer += "\"";
                    }
                }

                output_buffer += "/>\n";

                if (! flush(output_buffer, false))
                    return false;
            }
            output_buffer += "    </";
            output_buffer += TRIANGLES_TAG;
            output_buffer += ">\n   </";
            output_buffer += MESH_TAG;
            output_buffer += ">\n";
            output_buffer +=  "  </";
            output_buffer += OBJECT_TAG;
            output_buffer += ">\n";
        }

        // Force flush.
        return flush(output_buffer, true);
    }

    void _BBS_3MF_Exporter::add_transformation(std::stringstream &stream, const Transform3d &tr)
    {
        for (unsigned c = 0; c < 4; ++c) {
            for (unsigned r = 0; r < 3; ++r) {
                stream << tr(r, c);
                if (r != 2 || c != 3) stream << " ";
            }
        }
    }

    bool _BBS_3MF_Exporter::_add_build_to_model_stream(std::stringstream& stream, const BuildItemsList& build_items) const
    {
        // This happens for empty projects
        if (build_items.size() == 0) {
            stream << " <" << BUILD_TAG << "/>\n";
            return true;
        }

        stream << " <" << BUILD_TAG;
        if (m_production_ext)
            stream << " " << PUUID_ATTR << "=\"" << BUILD_UUID << "\"";
        stream << ">\n";

        for (const BuildItem& item : build_items) {
            stream << "  <" << ITEM_TAG << " " << OBJECTID_ATTR << "=\"" << item.id;
            if (m_production_ext)
                stream << "\" " << PUUID_ATTR << "=\"" << hex_wrap<boost::uint32_t>{item.id} << BUILD_UUID_SUFFIX;
            if (!item.path.empty())
                stream << "\" " << PPATH_ATTR << "=\"" << xml_escape(item.path);
            stream << "\" " << TRANSFORM_ATTR << "=\"";
            add_transformation(stream, item.transform);
            stream << "\" " << PRINTABLE_ATTR << "=\"" << item.printable;
            if (!item.auto_drop)
                stream << "\" " << AUTO_DROP_ATTR << "=\"0";
            stream << "\"/>\n";
        }

        stream << " </" << BUILD_TAG << ">\n";

        return true;
    }

    bool _BBS_3MF_Exporter::_add_cut_information_file_to_archive(mz_zip_archive &archive, Model &model)
    {
        std::string out = "";
        pt::ptree tree;

        unsigned int object_cnt = 0;
        for (const ModelObject* object : model.objects) {
            object_cnt++;
            if (!object->is_cut())
                continue;
            pt::ptree& obj_tree = tree.add("objects.object", "");

            obj_tree.put("<xmlattr>.id", object_cnt);

            // Store info for cut_id
            pt::ptree& cut_id_tree = obj_tree.add("cut_id", "");

            // store cut_id atributes
            cut_id_tree.put("<xmlattr>.id",             object->cut_id.id().id);
            cut_id_tree.put("<xmlattr>.check_sum",      object->cut_id.check_sum());
            cut_id_tree.put("<xmlattr>.connectors_cnt", object->cut_id.connectors_cnt());

            int volume_idx = -1;
            for (const ModelVolume* volume : object->volumes) {
                ++volume_idx;
                if (volume->is_cut_connector()) {
                    pt::ptree& connectors_tree = obj_tree.add("connectors.connector", "");
                    connectors_tree.put("<xmlattr>.volume_id",   volume_idx);
                    connectors_tree.put("<xmlattr>.type",        int(volume->cut_info.connector_type));
                    connectors_tree.put("<xmlattr>.r_tolerance", volume->cut_info.radius_tolerance);
                    connectors_tree.put("<xmlattr>.h_tolerance", volume->cut_info.height_tolerance);
                }
            }
        }

        if (!tree.empty()) {
            std::ostringstream oss;
            pt::write_xml(oss, tree);
            out = oss.str();

            // Post processing("beautification") of the output string for a better preview
            boost::replace_all(out, "><object", ">\n <object");
            boost::replace_all(out, "><cut_id", ">\n  <cut_id");
            boost::replace_all(out, "></cut_id>", ">\n  </cut_id>");
            boost::replace_all(out, "><connectors", ">\n  <connectors");
            boost::replace_all(out, "></connectors>", ">\n  </connectors>");
            boost::replace_all(out, "><connector", ">\n   <connector");
            boost::replace_all(out, "></connector>", ">\n   </connector>");
            boost::replace_all(out, "></object>", ">\n </object>");
            // OR just 
            boost::replace_all(out, "><", ">\n<");
        }

        if (!out.empty()) {
            if (!mz_zip_writer_add_mem(&archive, CUT_INFORMATION_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
                add_error("Unable to add cut information file to archive");
                return false;
            }
        }

        return true;
    }

    bool _BBS_3MF_Exporter::_add_layer_height_profile_file_to_archive(mz_zip_archive& archive, Model& model)
    {
        assert(is_decimal_separator_point());
        std::string out = "";
        char buffer[1024];

        unsigned int count = 0;
        for (const ModelObject* object : model.objects) {
            ++count;
            const std::vector<double>& layer_height_profile = object->layer_height_profile.get();
            if (layer_height_profile.size() >= 4 && layer_height_profile.size() % 2 == 0) {
                snprintf(buffer, 1024, "object_id=%d|", count);
                out += buffer;

                // Store the layer height profile as a single semicolon separated list.
                for (size_t i = 0; i < layer_height_profile.size(); ++i) {
                    snprintf(buffer, 1024, (i == 0) ? "%f" : ";%f", layer_height_profile[i]);
                    out += buffer;
                }

                out += "\n";
            }
        }

        if (!out.empty()) {
            if (!mz_zip_writer_add_mem(&archive, BBS_LAYER_HEIGHTS_PROFILE_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
                add_error("Unable to add layer heights profile file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format("Unable to add layer heights profile file to archive\n");
                return false;
            }
        }

        return true;
    }

    bool _BBS_3MF_Exporter::_add_layer_config_ranges_file_to_archive(mz_zip_archive& archive, Model& model)
    {
        std::string out = "";
        pt::ptree tree;

        unsigned int object_cnt = 0;
        for (const ModelObject* object : model.objects) {
            object_cnt++;
            const t_layer_config_ranges& ranges = object->layer_config_ranges;
            if (!ranges.empty())
            {
                pt::ptree& obj_tree = tree.add("objects.object","");

                obj_tree.put("<xmlattr>.id", object_cnt);

                // Store the layer config ranges.
                for (const auto& range : ranges) {
                    pt::ptree& range_tree = obj_tree.add("range", "");

                    // store minX and maxZ
                    range_tree.put("<xmlattr>.min_z", range.first.first);
                    range_tree.put("<xmlattr>.max_z", range.first.second);

                    // store range configuration
                    const ModelConfig& config = range.second;
                    for (const std::string& opt_key : config.keys()) {
                        pt::ptree& opt_tree = range_tree.add("option", config.opt_serialize(opt_key));
                        opt_tree.put("<xmlattr>.opt_key", opt_key);
                    }
                }
            }
        }

        if (!tree.empty()) {
            std::ostringstream oss;
            pt::write_xml(oss, tree);
            out = oss.str();

            // Post processing("beautification") of the output string for a better preview
            boost::replace_all(out, "><object",      ">\n <object");
            boost::replace_all(out, "><range",       ">\n  <range");
            boost::replace_all(out, "><option",      ">\n   <option");
            boost::replace_all(out, "></range>",     ">\n  </range>");
            boost::replace_all(out, "></object>",    ">\n </object>");
            // OR just
            boost::replace_all(out, "><",            ">\n<");
        }

        if (!out.empty()) {
            if (!mz_zip_writer_add_mem(&archive, LAYER_CONFIG_RANGES_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
                add_error("Unable to add layer heights profile file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format("Unable to add layer heights profile file to archive\n");
                return false;
            }
        }

        return true;
    }

    bool _BBS_3MF_Exporter::_add_brim_ear_points_file_to_archive(mz_zip_archive& archive, Model& model)
    {
        std::string out;
        char buffer[1024];

        unsigned int object_id = 0;
        for (const ModelObject* object : model.objects) {
            ++object_id;
            const BrimPoints& brim_points = object->brim_points;
            if (brim_points.empty())
                continue;

            std::snprintf(buffer, sizeof(buffer), "object_id=%u|", object_id);
            out += buffer;

            for (size_t i = 0; i < brim_points.size(); ++i) {
                const BrimPoint& point = brim_points[i];
                std::snprintf(buffer, sizeof(buffer), i == 0 ? "%f %f %f %f" : " %f %f %f %f",
                              point.pos(0), point.pos(1), point.pos(2), point.head_front_radius);
                out += buffer;
            }
            out += "\n";
        }

        if (!out.empty()) {
            out.insert(0, std::string("brim_points_format_version=") + std::to_string(brim_points_format_version) + "\n");
            if (!mz_zip_writer_add_mem(&archive, BRIM_EAR_POINTS_FILE.c_str(), (const void*) out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
                add_error("Unable to add brim ear points file to archive");
                return false;
            }
        }

        return true;
    }

    /*
    bool _BBS_3MF_Exporter::_add_sla_support_points_file_to_archive(mz_zip_archive& archive, Model& model)
    {
        assert(is_decimal_separator_point());
        std::string out = "";
        char buffer[1024];

        unsigned int count = 0;
        for (const ModelObject* object : model.objects) {
            ++count;
            const std::vector<sla::SupportPoint>& sla_support_points = object->sla_support_points;
            if (!sla_support_points.empty()) {
                sprintf(buffer, "object_id=%d|", count);
                out += buffer;

                // Store the layer height profile as a single space separated list.
                for (size_t i = 0; i < sla_support_points.size(); ++i) {
                    sprintf(buffer, (i==0 ? "%f %f %f %f %f" : " %f %f %f %f %f"),  sla_support_points[i].pos(0), sla_support_points[i].pos(1), sla_support_points[i].pos(2), sla_support_points[i].head_front_radius, (float)sla_support_points[i].is_new_island);
                    out += buffer;
                }
                out += "\n";
            }
        }

        if (!out.empty()) {
            // Adds version header at the beginning:
            //out = std::string("support_points_format_version=") + std::to_string(support_points_format_version) + std::string("\n") + out;

            if (!mz_zip_writer_add_mem(&archive, SLA_SUPPORT_POINTS_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
                add_error("Unable to add sla support points file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format("Unable to add sla support points file to archive\n");
                return false;
            }
        }
        return true;
    }

    bool _BBS_3MF_Exporter::_add_sla_drain_holes_file_to_archive(mz_zip_archive& archive, Model& model)
    {
        assert(is_decimal_separator_point());
        const char *const fmt = "object_id=%d|";
        std::string out;

        unsigned int count = 0;
        for (const ModelObject* object : model.objects) {
            ++count;
            sla::DrainHoles drain_holes = object->sla_drain_holes;

            // The holes were placed 1mm above the mesh in the first implementation.
            // This was a bad idea and the reference point was changed in 2.3 so
            // to be on the mesh exactly. The elevated position is still saved
            // in 3MFs for compatibility reasons.
            for (sla::DrainHole& hole : drain_holes) {
                hole.pos -= hole.normal.normalized();
                hole.height += 1.f;
            }

            if (!drain_holes.empty()) {
                out += string_printf(fmt, count);

                // Store the layer height profile as a single space separated list.
                for (size_t i = 0; i < drain_holes.size(); ++i)
                    out += string_printf((i == 0 ? "%f %f %f %f %f %f %f %f" : " %f %f %f %f %f %f %f %f"),
                                         drain_holes[i].pos(0),
                                         drain_holes[i].pos(1),
                                         drain_holes[i].pos(2),
                                         drain_holes[i].normal(0),
                                         drain_holes[i].normal(1),
                                         drain_holes[i].normal(2),
                                         drain_holes[i].radius,
                                         drain_holes[i].height);

                out += "\n";
            }
        }

        if (!out.empty()) {
            // Adds version header at the beginning:
            //out = std::string("drain_holes_format_version=") + std::to_string(drain_holes_format_version) + std::string("\n") + out;

            if (!mz_zip_writer_add_mem(&archive, SLA_DRAIN_HOLES_FILE.c_str(), static_cast<const void*>(out.data()), out.length(), mz_uint(MZ_DEFAULT_COMPRESSION))) {
                add_error("Unable to add sla support points file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format("Unable to add sla support points file to archive\n");
                return false;
            }
        }
        return true;
    }*/

    bool _BBS_3MF_Exporter::_add_print_config_file_to_archive(mz_zip_archive& archive, const DynamicPrintConfig &config)
    {
        assert(is_decimal_separator_point());
        char buffer[1024];
        snprintf(buffer, 1024, "; %s\n\n", header_slic3r_generated().c_str());
        std::string out = buffer;

        for (const std::string &key : config.keys())
            if (key != "compatible_printers")
                out += "; " + key + " = " + config.opt_serialize(key) + "\n";

        if (!out.empty()) {
            if (!mz_zip_writer_add_mem(&archive, BBS_PRINT_CONFIG_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
                add_error("Unable to add print config file to archive");
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format("Unable to add print config file to archive\n");
                return false;
            }
        }

        return true;
    }

    //BBS: add project config file logic for new json format
    bool _BBS_3MF_Exporter::_add_project_config_file_to_archive(mz_zip_archive& archive, const DynamicPrintConfig &config, Model& model, En3mfType type_3mf)
    {
        const std::string mapping_error = validate_project_filament_mapping(config, true);
        if (!mapping_error.empty()) {
            add_error("Invalid project filament nozzle mapping: " + mapping_error);
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": " << mapping_error;
            return false;
        }

        const std::string& temp_path = model.get_backup_path();
        std::string temp_file = temp_path + std::string("/") + "_temp_1.config";
        std::string        version{CREALITYPRINT_VERSION};
        switch (type_3mf) {
        case Slic3r::En3mfType::From_BBS: {
            version = COMATIBLE_BAMBU_3MF_VERSION;
            break;
        }
        case Slic3r::En3mfType::From_Orca: {
            version = COMATIBLE_ORCA_3MF_VERSION;
            break;
        }
        case Slic3r::En3mfType::From_Creality: {
            break;
        }
        default: break;
        }
        config.save_to_json(temp_file, std::string("project_settings"), std::string("project"), version);
        return _add_file_to_archive(archive, BBS_PROJECT_CONFIG_FILE, temp_file);
    }

    //BBS: add project embedded preset files
    bool _BBS_3MF_Exporter::_add_project_embedded_presets_to_archive(mz_zip_archive& archive, Model& model, std::vector<Preset*> project_presets)
    {
        char buffer[1024];
        snprintf(buffer, 1024, "; %s\n\n", header_slic3r_generated().c_str());
        std::string out = buffer;
        int print_count = 0, filament_count = 0, printer_count = 0;
        const std::string& temp_path = model.get_backup_path();

        for (int i = 0; i < project_presets.size(); i++)
        {
            Preset* preset = project_presets[i];

            if (preset) {
                preset->file = temp_path + std::string("/") + "_temp_1.config";
                DynamicPrintConfig& config = preset->config;
                //config.save(preset->file);
                config.save_to_json(preset->file, preset->name, std::string("project"), preset->version.to_string());
                if (has_nozzle_type_parameters(config)) {
                    nlohmann::json metadata;
                    {
                        boost::nowide::ifstream input(preset->file);
                        input >> metadata;
                    }
                    metadata["alias"] = preset->alias;
                    if (preset->type == Preset::TYPE_FILAMENT)
                        metadata[BBL_JSON_KEY_FILAMENT_ID] = preset->filament_id;
                    boost::nowide::ofstream output(preset->file, std::ios::binary | std::ios::trunc);
                    output << metadata.dump(4);
                    if (!output)
                        return false;
                }

                std::string dest_file;
                if (preset->type == Preset::TYPE_PRINT) {
                    dest_file = (boost::format(EMBEDDED_PRINT_FILE_FORMAT) % (print_count + 1)).str();
                    print_count++;
                }
                else if (preset->type == Preset::TYPE_FILAMENT) {
                    dest_file = (boost::format(EMBEDDED_FILAMENT_FILE_FORMAT) % (filament_count + 1)).str();
                    filament_count++;
                }
                else if (preset->type == Preset::TYPE_PRINTER) {
                    dest_file = (boost::format(EMBEDDED_PRINTER_FILE_FORMAT) % (printer_count + 1)).str();
                    printer_count++;
                }
                else
                    continue;

                if (!_add_file_to_archive(archive, dest_file, preset->file))
                    return false;
            }
        }

        return true;
    }

    bool _BBS_3MF_Exporter::_add_model_config_file_to_archive(mz_zip_archive& archive, const Model& model, PlateDataPtrs& plate_data_list, const ObjectToObjectDataMap &objects_data, int export_plate_idx, bool save_gcode, bool use_loaded_id)
    {
        std::stringstream stream;
        // Store mesh transformation in full precision, as the volumes are stored transformed and they need to be transformed back
        // when loaded as accurately as possible.
		stream << std::setprecision(std::numeric_limits<double>::max_digits10);
        stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
        stream << "<" << CONFIG_TAG << ">\n";

        if (!m_skip_model)
        for (const ObjectToObjectDataMap::value_type& obj_metadata : objects_data) {
            auto object_data = obj_metadata.second;
            const ModelObject *obj = object_data.object;
            if (obj != nullptr) {
                // Output of instances count added because of github #3435, currently not used by PrusaSlicer
                //stream << "  <"  << OBJECT_TAG << " " << ID_ATTR << "=\"" << obj_metadata.first << "\" " << INSTANCESCOUNT_ATTR << "=\"" << obj->instances.size() << "\">\n";
                stream << "  <" << OBJECT_TAG << " " << ID_ATTR << "=\"" << object_data.object_id << "\">\n";

                // stores object's name
                if (!obj->name.empty())
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"name\" " << VALUE_ATTR << "=\"" << xml_escape(obj->name) << "\"/>\n";

                //BBS: store object's module name
                if (!obj->module_name.empty())
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"module\" " << VALUE_ATTR << "=\"" << xml_escape(obj->module_name) << "\"/>\n";

                // stores object's config data
                for (const std::string& key : obj->config.keys()) {
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << key << "\" " << VALUE_ATTR << "=\"" << xml_escape_double_quotes_attribute_value(obj->config.opt_serialize(key)) << "\"/>\n";
                }

                for (const ModelVolume* volume : obj_metadata.second.object->volumes) {
                    if (volume != nullptr) {
                        const VolumeToObjectIDMap& objectIDs = obj_metadata.second.volumes_objectID;
                        VolumeToObjectIDMap::const_iterator it = objectIDs.find(volume);
                        if (it != objectIDs.end()) {
                            // Persist stable logical-part identity for assembly-model mesh rebinding.
                            if (volume->is_model_part())
                                volume->ensure_part_guid();

                            stream << "    <" << PART_TAG << " ";
                            //stream << FIRST_TRIANGLE_ID_ATTR << "=\"" << it->second.first_triangle_id << "\" ";
                            //stream << LAST_TRIANGLE_ID_ATTR << "=\"" << it->second.last_triangle_id << "\" ";
                            int volume_id = it->second;
                            if (m_share_mesh && volume_id == 0)
                                volume_id = m_volume_paths.find(volume)->second.second;
                            stream << ID_ATTR << "=\"" << volume_id << "\" ";

                            stream << SUBTYPE_ATTR << "=\"" << ModelVolume::type_to_string(volume->type()) << "\"";
                            if (!volume->part_guid().empty())
                                stream << " " << PART_GUID_KEY << "=\"" << xml_escape(volume->part_guid()) << "\"";
                            stream << ">\n";
                            //stream << "    <" << PART_TAG << " " << ID_ATTR << "=\"" << it->second << "\" " << SUBTYPE_ATTR << "=\"" << ModelVolume::type_to_string(volume->type()) << "\">\n";

                            // stores volume's name
                            if (!volume->name.empty())
                                stream << "      <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << NAME_KEY << "\" " << VALUE_ATTR << "=\"" << xml_escape(volume->name) << "\"/>\n";
                                //stream << "      <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << NAME_KEY << "\" " << VALUE_ATTR << "=\"" << xml_escape(volume->name) << "\"/>\n";

                            // stores volume's modifier field (legacy, to support old slicers)
                            /*if (volume->is_modifier())
                                stream << "      <" << METADATA_TAG << " " << TYPE_ATTR << "=\"" << PART_TYPE << "\" " << KEY_ATTR << "=\"" << MODIFIER_KEY << "\" " << VALUE_ATTR << "=\"1\"/>\n";
                            // stores volume's type (overrides the modifier field above)
                            stream << "      <" << METADATA_TAG << " " << TYPE_ATTR << "=\"" << PART_TYPE << "\" " << KEY_ATTR << "=\"" << PART_TYPE_KEY << "\" " <<
                                VALUE_ATTR << "=\"" << ModelVolume::type_to_string(volume->type()) << "\"/>\n";*/

                            // stores volume's local matrix
                            stream << "      <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << MATRIX_KEY << "\" " << VALUE_ATTR << "=\"";
                            Transform3d matrix = volume->get_matrix() * volume->source.transform.get_matrix();
                            for (int r = 0; r < 4; ++r) {
                                for (int c = 0; c < 4; ++c) {
                                    stream << matrix(r, c);
                                    if (r != 3 || c != 3)
                                        stream << " ";
                                }
                            }
                            stream << "\"/>\n";

                            // stores volume's source data
                            {
                                std::string input_file = xml_escape(m_fullpath_sources ? volume->source.input_file : boost::filesystem::path(volume->source.input_file).filename().string());
                                //std::string prefix = std::string("      <") + METADATA_TAG + " " + KEY_ATTR + "=\"";
                                std::string prefix = std::string("      <") + METADATA_TAG + " " + KEY_ATTR + "=\"";
                                if (! volume->source.input_file.empty()) {
                                    stream << prefix << SOURCE_FILE_KEY      << "\" " << VALUE_ATTR << "=\"" << input_file << "\"/>\n";
                                    stream << prefix << SOURCE_OBJECT_ID_KEY << "\" " << VALUE_ATTR << "=\"" << volume->source.object_idx << "\"/>\n";
                                    stream << prefix << SOURCE_VOLUME_ID_KEY << "\" " << VALUE_ATTR << "=\"" << volume->source.volume_idx << "\"/>\n";
                                    stream << prefix << SOURCE_OFFSET_X_KEY  << "\" " << VALUE_ATTR << "=\"" << volume->source.mesh_offset(0) << "\"/>\n";
                                    stream << prefix << SOURCE_OFFSET_Y_KEY  << "\" " << VALUE_ATTR << "=\"" << volume->source.mesh_offset(1) << "\"/>\n";
                                    stream << prefix << SOURCE_OFFSET_Z_KEY  << "\" " << VALUE_ATTR << "=\"" << volume->source.mesh_offset(2) << "\"/>\n";
                                }
                                assert(! volume->source.is_converted_from_inches || ! volume->source.is_converted_from_meters);
                                if (volume->source.is_converted_from_inches)
                                    stream << prefix << SOURCE_IN_INCHES << "\" " << VALUE_ATTR << "=\"1\"/>\n";
                                else if (volume->source.is_converted_from_meters)
                                    stream << prefix << SOURCE_IN_METERS << "\" " << VALUE_ATTR << "=\"1\"/>\n";
                            }

                            if (volume->surface_color_data.source_kind() == SurfaceColorSourceKind::ImageTexture) {
                                if (!has_valid_image_texture_payload(*volume)) {
                                    add_error("Refusing to save metadata for an invalid active ImageTexture payload");
                                    return false;
                                }
                                const ImageTextureData &texture = *volume->surface_color_data.image_texture();
                                const std::string prefix = std::string("      <") + METADATA_TAG + " " + KEY_ATTR + "=\"";
                                stream << prefix << SURFACE_COLOR_SOURCE_KEY << "\" " << VALUE_ATTR << "=\""
                                       << SURFACE_COLOR_SOURCE_IMAGE_TEXTURE << "\"/>\n";
                                stream << prefix << IMAGE_TEXTURE_SCHEMA_VERSION_KEY << "\" " << VALUE_ATTR << "=\""
                                       << IMAGE_TEXTURE_SCHEMA_VERSION << "\"/>\n";
                                stream << prefix << IMAGE_TEXTURE_UV_ORIGIN_KEY << "\" " << VALUE_ATTR << "=\""
                                       << format_surface_uv_origin(texture.sampling.uv_origin) << "\"/>\n";
                                stream << prefix << IMAGE_TEXTURE_ALPHA_MODE_KEY << "\" " << VALUE_ATTR << "=\""
                                       << format_raster_alpha_mode(texture.image.alpha_mode) << "\"/>\n";
                                stream << prefix << UV_MAP_GENERATOR_VERSION_KEY << "\" " << VALUE_ATTR << "=\""
                                       << texture.uv_map_generator_version << "\"/>\n";
                            } else if (volume->surface_color_data.source_kind() == SurfaceColorSourceKind::RawAtlas) {
                                if (!has_valid_raw_atlas_payload(*volume)) {
                                    add_error("Refusing to save metadata for an invalid raw filament atlas payload");
                                    return false;
                                }
                                const size_t volume_index = size_t(std::find(obj->volumes.begin(), obj->volumes.end(), volume) - obj->volumes.begin());
                                const std::string prefix = std::string("      <") + METADATA_TAG + " " + KEY_ATTR + "=\"";
                                stream << prefix << SURFACE_COLOR_SOURCE_KEY << "\" " << VALUE_ATTR << "=\""
                                       << SURFACE_COLOR_SOURCE_RAW_ATLAS << "\"/>\n";
                                stream << prefix << RAW_ATLAS_PART_KEY << "\" " << VALUE_ATTR << "=\""
                                       << xml_escape(raw_atlas_part_path(model, *obj, volume_index)) << "\"/>\n";
                            }

                            // stores volume's config data
                            for (const std::string& key : volume->config.keys()) {
                                if (key == SURFACE_COLOR_SOURCE_KEY || key == RAW_ATLAS_PART_KEY ||
                                    key == IMAGE_TEXTURE_SCHEMA_VERSION_KEY ||
                                    key == IMAGE_TEXTURE_UV_ORIGIN_KEY || key == IMAGE_TEXTURE_ALPHA_MODE_KEY ||
                                    key == UV_MAP_GENERATOR_VERSION_KEY)
                                    continue;
                                stream << "      <" << METADATA_TAG << " "<< KEY_ATTR << "=\"" << key << "\" " << VALUE_ATTR << "=\"" << xml_escape_double_quotes_attribute_value(volume->config.opt_serialize(key)) << "\"/>\n";
                            }

                            if (const std::optional<EmbossShape> &es = volume->emboss_shape;
                                es.has_value())
                                to_xml(stream, *es, *volume, archive);
                    
                            if (const std::optional<TextConfiguration> &tc = volume->text_configuration;
                                tc.has_value())
                                TextConfigurationSerialization::to_xml(stream, *tc);

                            // stores mesh's statistics
                            const RepairedMeshErrors& stats = volume->mesh().stats().repaired_errors;
                            stream << "      <" << MESH_STAT_TAG << " ";
                            stream << MESH_STAT_EDGES_FIXED        << "=\"" << stats.edges_fixed        << "\" ";
                            stream << MESH_STAT_DEGENERATED_FACETS << "=\"" << stats.degenerate_facets  << "\" ";
                            stream << MESH_STAT_FACETS_REMOVED     << "=\"" << stats.facets_removed     << "\" ";
                            stream << MESH_STAT_FACETS_RESERVED    << "=\"" << stats.facets_reversed    << "\" ";
                            stream << MESH_STAT_BACKWARDS_EDGES    << "=\"" << stats.backwards_edges    << "\"/>\n";

                            stream << "    </" << PART_TAG << ">\n";
                        }
                    }
                }

                stream << "  </" << OBJECT_TAG << ">\n";
            }
        }

        //BBS: store plate related logic
        std::vector<std::string> gcode_paths;
        for (unsigned int i = 0; i < (unsigned int)plate_data_list.size(); ++i)
        {
            PlateData* plate_data = plate_data_list[i];
            int instance_size = plate_data->objects_and_instances.size();

            if (plate_data != nullptr) {
                stream << "  <" << PLATE_TAG << ">\n";
                //plate index
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << PLATERID_ATTR << "\" " << VALUE_ATTR << "=\"" << plate_data->plate_index + 1 << "\"/>\n";
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << PLATER_NAME_ATTR << "\" " << VALUE_ATTR << "=\"" <<  xml_escape(plate_data->plate_name.c_str()) << "\"/>\n";
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << LOCK_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha<< plate_data->locked<< "\"/>\n";
                ConfigOption* bed_type_opt = plate_data->config.option("curr_bed_type");
                t_config_enum_names bed_type_names = ConfigOptionEnum<BedType>::get_enum_names();
                if (bed_type_opt != nullptr && bed_type_names.size() > bed_type_opt->getInt())
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << BED_TYPE_ATTR << "\" " << VALUE_ATTR << "=\"" << bed_type_names[bed_type_opt->getInt()] << "\"/>\n";

                ConfigOption* print_sequence_opt = plate_data->config.option("print_sequence");
                t_config_enum_names print_sequence_names = ConfigOptionEnum<PrintSequence>::get_enum_names();
                if (print_sequence_opt != nullptr && print_sequence_names.size() > print_sequence_opt->getInt())
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << PRINT_SEQUENCE_ATTR << "\" " << VALUE_ATTR << "=\"" << print_sequence_names[print_sequence_opt->getInt()] << "\"/>\n";

                ConfigOption* first_layer_sequence_choice_opt = plate_data->config.option("first_layer_sequence_choice");
                if (first_layer_sequence_choice_opt != nullptr) {
                    t_config_enum_names sequence_names = ConfigOptionEnum<LayerSeq>::get_enum_names();
                    if (sequence_names.size() > first_layer_sequence_choice_opt->getInt())
                        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << FIRST_LAYER_SEQUENCE_CHOICE_ATTR << "\" " << VALUE_ATTR << "=\"" << sequence_names[first_layer_sequence_choice_opt->getInt()] << "\"/>\n";
                }

                ConfigOptionInts *first_layer_print_sequence_opt = plate_data->config.option<ConfigOptionInts>("first_layer_print_sequence");
                if (first_layer_print_sequence_opt != nullptr) {
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << FIRST_LAYER_PRINT_SEQUENCE_ATTR << "\" " << VALUE_ATTR << "=\"";
                    const std::vector<int>& values = first_layer_print_sequence_opt->values;
                    for (int i = 0; i < values.size(); ++i) {
                        stream << values[i];
                        if (i != (values.size() - 1))
                            stream << " ";
                    }
                    stream << "\"/>\n";
                }


                ConfigOption* other_layers_sequence_choice_opt = plate_data->config.option("other_layers_sequence_choice");
                if (other_layers_sequence_choice_opt != nullptr) {
                    t_config_enum_names sequence_names = ConfigOptionEnum<LayerSeq>::get_enum_names();
                    if (sequence_names.size() > other_layers_sequence_choice_opt->getInt())
                        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << OTHER_LAYERS_SEQUENCE_CHOICE_ATTR << "\" " << VALUE_ATTR << "=\"" << sequence_names[other_layers_sequence_choice_opt->getInt()] << "\"/>\n";
                }

                ConfigOptionInts *other_layers_print_sequence_opt = plate_data->config.option<ConfigOptionInts>("other_layers_print_sequence");
                if (other_layers_print_sequence_opt != nullptr) {
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << OTHER_LAYERS_PRINT_SEQUENCE_ATTR << "\" " << VALUE_ATTR << "=\"";
                    const std::vector<int> &values = other_layers_print_sequence_opt->values;
                    for (int i = 0; i < values.size(); ++i) {
                        stream << values[i];
                        if (i != (values.size() - 1))
                            stream << " ";
                    }
                    stream << "\"/>\n";
                }

                const ConfigOptionInt *sequence_nums_opt = dynamic_cast<const ConfigOptionInt *>(plate_data->config.option("other_layers_print_sequence_nums"));
                if (sequence_nums_opt != nullptr) {
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << OTHER_LAYERS_PRINT_SEQUENCE_NUMS_ATTR << "\" " << VALUE_ATTR << "=\"" << sequence_nums_opt->getInt() << "\"/>\n";
                }

                ConfigOption* spiral_mode_opt = plate_data->config.option("spiral_mode");
                if (spiral_mode_opt)
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << SPIRAL_VASE_MODE << "\" " << VALUE_ATTR << "=\"" << spiral_mode_opt->getBool() << "\"/>\n";

                if (save_gcode)
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << GCODE_FILE_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha << xml_escape(plate_data->gcode_file) << "\"/>\n";
                if (!plate_data->gcode_file.empty()) {
                    gcode_paths.push_back(plate_data->gcode_file);
                }
                if (plate_data->plate_thumbnail.is_valid()) {
                    std::string thumbnail_file_in_3mf = (boost::format(THUMBNAIL_FILE_FORMAT) % (plate_data->plate_index + 1)).str();
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << THUMBNAIL_FILE_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha << thumbnail_file_in_3mf << "\"/>\n";
                }
                else if (!plate_data->thumbnail_file.empty() && (boost::filesystem::exists(plate_data->thumbnail_file))){
                    std::string thumbnail_file_in_3mf = (boost::format(THUMBNAIL_FILE_FORMAT) % (plate_data->plate_index + 1)).str();
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << THUMBNAIL_FILE_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha << thumbnail_file_in_3mf << "\"/>\n";
                }

                if (!plate_data->no_light_thumbnail_file.empty()){
                    std::string no_light_thumbnail_file_in_3mf = (boost::format(NO_LIGHT_THUMBNAIL_FILE_FORMAT) % (plate_data->plate_index + 1)).str();
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << NO_LIGHT_THUMBNAIL_FILE_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha << no_light_thumbnail_file_in_3mf << "\"/>\n";
                }

                if (!plate_data->top_file.empty()) {
                    std::string top_file_in_3mf = (boost::format(TOP_FILE_FORMAT) % (plate_data->plate_index + 1)).str();
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << TOP_FILE_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha << top_file_in_3mf << "\"/>\n";
                }

                if (!plate_data->pick_file.empty()) {
                    std::string pick_file_in_3mf = (boost::format(PICK_FILE_FORMAT) % (plate_data->plate_index + 1)).str();
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << PICK_FILE_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha << pick_file_in_3mf << "\"/>\n";
                }

                /*if (!plate_data->pattern_file.empty()) {
                    std::string pattern_file_in_3mf = (boost::format(PATTERN_FILE_FORMAT) % (plate_data->plate_index + 1)).str();
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << PATTERN_FILE_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha << pattern_file_in_3mf << "\"/>\n";
                }*/
                if (!plate_data->pattern_bbox_file.empty()) {
                    std::string pattern_bbox_file_in_3mf = (boost::format(PATTERN_CONFIG_FILE_FORMAT) % (plate_data->plate_index + 1)).str();
                    stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << PATTERN_BBOX_FILE_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha << pattern_bbox_file_in_3mf << "\"/>\n";
                }

                if (!m_skip_model && instance_size > 0)
                {
                    for (unsigned int j = 0; j < instance_size; ++j)
                    {
                        stream << "    <" << INSTANCE_TAG << ">\n";
                        int obj_id = plate_data->objects_and_instances[j].first;
                        int inst_id = plate_data->objects_and_instances[j].second;
                        int identify_id = 0;
                        ModelObject* obj = NULL;
                        ModelInstance* inst = NULL;
                        if (obj_id >= model.objects.size()) {
                            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__ << boost::format("invalid object id %1%\n")%obj_id;
                        }
                        else
                            obj =  model.objects[obj_id];

                        if (obj && (inst_id >= obj->instances.size())) {
                            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__ << boost::format("invalid instance id %1%\n")%inst_id;
                        }
                        else if (obj){
                            inst =  obj->instances[inst_id];
                            if (use_loaded_id && (inst->loaded_id > 0))
                                identify_id = inst->loaded_id;
                            else
                                identify_id = inst->id().id;
                        }
                        obj_id = objects_data.find(obj)->second.object_id;

                        stream << "      <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << OBJECT_ID_ATTR << "\" " << VALUE_ATTR << "=\"" << obj_id << "\"/>\n";
                        stream << "      <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << INSTANCEID_ATTR << "\" " << VALUE_ATTR << "=\"" << inst_id << "\"/>\n";
                        stream << "      <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << IDENTIFYID_ATTR << "\" " << VALUE_ATTR << "=\"" << identify_id << "\"/>\n";
                        stream << "    </" << INSTANCE_TAG << ">\n";
                    }
                }
                stream << "  </" << PLATE_TAG << ">\n";
            }
        }

        // write model rels
        if (save_gcode)
            _add_relationships_file_to_archive(archive, BBS_MODEL_CONFIG_RELS_FILE, gcode_paths, {"http://schemas.bambulab.com/package/2021/gcode"}, Slic3r::PackingTemporaryData(), export_plate_idx);

        if (!m_skip_model) {
        //BBS: store assemble related info
        stream << "  <" << ASSEMBLE_TAG << ">\n";
        for (const ObjectToObjectDataMap::value_type& obj_metadata : objects_data) {
            auto object_data = obj_metadata.second;
            const ModelObject* obj = object_data.object;
            if (obj != nullptr) {
                for (int instance_idx = 0; instance_idx < obj->instances.size(); ++instance_idx) {
                    if (obj->instances[instance_idx]->is_assemble_initialized()) {
                        stream << "   <" << ASSEMBLE_ITEM_TAG << " " << OBJECT_ID_ATTR << "=\"" << object_data.object_id << "\" ";
                        stream << INSTANCEID_ATTR << "=\"" << instance_idx << "\" " << TRANSFORM_ATTR << "=\"";
                            for (unsigned c = 0; c < 4; ++c) {
                                for (unsigned r = 0; r < 3; ++r) {
                                    const Transform3d assemble_trans = obj->instances[instance_idx]->get_assemble_transformation().get_matrix();
                                    stream << assemble_trans(r, c);
                                    if (r != 2 || c != 3)
                                        stream << " ";
                                }
                            }

                        stream << "\" ";

                        stream << OFFSET_ATTR << "=\"";
                        const Vec3d ofs2ass = obj->instances[instance_idx]->get_offset_to_assembly();
                        stream << ofs2ass(0) << " " << ofs2ass(1) << " " << ofs2ass(2);
                    stream << "\" />\n";
                    }
                }
                for (int volume_idx = 0; volume_idx < int(obj->volumes.size()); ++volume_idx) {
                    const ModelVolume *volume = obj->volumes[volume_idx];
                    if (volume == nullptr || !volume->is_assemble_initialized())
                        continue;
                    stream << "   <" << ASSEMBLE_ITEM_TAG << " " << OBJECT_ID_ATTR << "=\"" << object_data.object_id << "\" ";
                    stream << VOLUMEID_ATTR << "=\"" << volume_idx << "\" " << TRANSFORM_ATTR << "=\"";
                    const Transform3d volume_transform = volume->get_assemble_transformation().get_matrix();
                    for (unsigned c = 0; c < 4; ++c) {
                        for (unsigned r = 0; r < 3; ++r) {
                            stream << volume_transform(r, c);
                            if (r != 2 || c != 3)
                                stream << " ";
                        }
                    }
                    stream << "\" />\n";
                }
            }
        }
        stream << "  </" << ASSEMBLE_TAG << ">\n";
        }

        stream << "</" << CONFIG_TAG << ">\n";

        std::string out = stream.str();
        if (!mz_zip_writer_add_mem(&archive, BBS_MODEL_CONFIG_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format("Unable to add model config file to archive\n");
            add_error("Unable to add model config file to archive");
            return false;
        }

        return true;
    }

    bool _BBS_3MF_Exporter::_add_slice_info_config_file_to_archive(mz_zip_archive& archive, const Model& model, PlateDataPtrs& plate_data_list, const ObjectToObjectDataMap &objects_data, const DynamicPrintConfig& config,En3mfType type_3mf)
    {
        std::stringstream stream;
        // Store mesh transformation in full precision, as the volumes are stored transformed and they need to be transformed back
        // when loaded as accurately as possible.
		stream << std::setprecision(std::numeric_limits<double>::max_digits10);
        stream << std::setiosflags(std::ios::fixed) << std::setprecision(2);
        stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
        stream << "<" << CONFIG_TAG << ">\n";

        // save slice header for debug
        stream << "  <" << SLICE_HEADER_TAG << ">\n";
        if (type_3mf == En3mfType::From_Creality) {
            stream << "    <" << SLICE_HEADER_ITEM_TAG << " " << KEY_ATTR << "=\"" << "X-CX-Client-Type"    << "\" " << VALUE_ATTR << "=\"" << "creality_print" << "\"/>\n";
            stream << "    <" << SLICE_HEADER_ITEM_TAG << " " << KEY_ATTR << "=\"" << "X-CX-Client-Version" << "\" " << VALUE_ATTR << "=\"" << convert_to_full_version(CREALITYPRINT_VERSION) << "\"/>\n";
        }
		else if (type_3mf == En3mfType::From_BBS || type_3mf == En3mfType::From_Orca) {
        stream << "    <" << SLICE_HEADER_ITEM_TAG << " " << KEY_ATTR << "=\"" << "X-BBL-Client-Type"    << "\" " << VALUE_ATTR << "=\"" << "slicer" << "\"/>\n";
			stream << "    <" << SLICE_HEADER_ITEM_TAG << " " << KEY_ATTR << "=\"" << "X-BBL-Client-Version" << "\" " << VALUE_ATTR << "=\"" << convert_to_full_version(COMATIBLE_BAMBU_3MF_VERSION) << "\"/>\n";
		}
        stream << "  </" << SLICE_HEADER_TAG << ">\n";

        for (unsigned int i = 0; i < (unsigned int)plate_data_list.size(); ++i)
        {
            PlateData* plate_data = plate_data_list[i];
            //int instance_size = plate_data->objects_and_instances.size();

            if (plate_data != nullptr && plate_data->is_sliced_valid) {
                stream << "  <" << PLATE_TAG << ">\n";
                //plate index
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << PLATE_IDX_ATTR        << "\" " << VALUE_ATTR << "=\"" << plate_data->plate_index + 1 << "\"/>\n";

                int timelapse_type = int(config.opt_enum<TimelapseType>("timelapse_type"));
                for (auto it = plate_data->warnings.begin(); it != plate_data->warnings.end(); it++) {
                    if (it->msg == NOT_GENERATE_TIMELAPSE) {
                        timelapse_type = -1;
                        break;
                    }
                }
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << PRINTER_MODEL_ID_ATTR       << "\" " << VALUE_ATTR << "=\"" << plate_data->printer_model_id << "\"/>\n";
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << NOZZLE_DIAMETERS_ATTR       << "\" " << VALUE_ATTR << "=\"" << plate_data->nozzle_diameters << "\"/>\n";
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << TIMELAPSE_TYPE_ATTR << "\" " << VALUE_ATTR << "=\"" << timelapse_type << "\"/>\n";
                //stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << TIMELAPSE_ERROR_CODE_ATTR << "\" " << VALUE_ATTR << "=\"" << plate_data->timelapse_warning_code << "\"/>\n";
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << SLICE_PREDICTION_ATTR << "\" " << VALUE_ATTR << "=\"" << plate_data->get_gcode_prediction_str() << "\"/>\n";
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << SLICE_WEIGHT_ATTR      << "\" " << VALUE_ATTR << "=\"" <<  plate_data->get_gcode_weight_str() << "\"/>\n";
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << OUTSIDE_ATTR      << "\" " << VALUE_ATTR << "=\"" << std::boolalpha<< plate_data->toolpath_outside << "\"/>\n";
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << SUPPORT_USED_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha<< plate_data->is_support_used << "\"/>\n";
                stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\"" << LABEL_OBJECT_ENABLED_ATTR << "\" " << VALUE_ATTR << "=\"" << std::boolalpha<< plate_data->is_label_object_enabled << "\"/>\n";

                for (auto it = plate_data->objects_and_instances.begin(); it != plate_data->objects_and_instances.end(); it++)
                {
                        int obj_id = it->first;
                        int inst_id = it->second;
                        int identify_id = 0;
                        ModelObject* obj = NULL;
                        ModelInstance* inst = NULL;
                        if (obj_id >= model.objects.size()) {
                            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__ << boost::format("invalid object id %1%\n")%obj_id;
                            continue;
                        }
                        obj =  model.objects[obj_id];

                        if (obj && (inst_id >= obj->instances.size())) {
                            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ":" << __LINE__ << boost::format("invalid instance id %1%\n")%inst_id;
                            continue;
                        }
                        inst =  obj->instances[inst_id];
                        if (m_use_loaded_id && (inst->loaded_id > 0))
                            identify_id = inst->loaded_id;
                        else
                            identify_id = inst->id().id;
                        bool skipped = std::find(plate_data->skipped_objects.begin(), plate_data->skipped_objects.end(), identify_id) !=
                                       plate_data->skipped_objects.end();
                        stream << "    <" << OBJECT_TAG << " " << IDENTIFYID_ATTR << "=\"" << std::to_string(identify_id) << "\" " << NAME_ATTR << "=\"" << xml_escape(obj->name)
                               << "\" " << SKIPPED_ATTR << "=\"" << (skipped ? "true" : "false")
                               << "\" />\n";
                }

                for (auto it = plate_data->slice_filaments_info.begin(); it != plate_data->slice_filaments_info.end(); it++)
                {
                    stream << "    <" << FILAMENT_TAG << " " << FILAMENT_ID_TAG << "=\"" << std::to_string(it->id + 1) << "\" "
                           << FILAMENT_TRAY_INFO_ID_TAG <<"=\""<< it->filament_id <<"\" "
                           << FILAMENT_TYPE_TAG << "=\"" << it->type << "\" "
                           << FILAMENT_COLOR_TAG << "=\"" << it->color << "\" "
                           << FILAMENT_USED_M_TAG << "=\"" << it->used_m << "\" "
                           << FILAMENT_USED_G_TAG << "=\"" << it->used_g << "\" />\n";
                }

                for (auto it = plate_data->warnings.begin(); it != plate_data->warnings.end(); it++) {
                    stream << "    <" << SLICE_WARNING_TAG << " msg=\"" << it->msg << "\" level=\"" << std::to_string(it->level) << "\" error_code =\"" << it->error_code << "\"  />\n";
                }
                stream << "  </" << PLATE_TAG << ">\n";
            }
        }
        stream << "</" << CONFIG_TAG << ">\n";

        std::string out = stream.str();

        if (!mz_zip_writer_add_mem(&archive, SLICE_INFO_CONFIG_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add model config file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", store  slice-info to 3mf,  length %1%, failed\n") % out.length();
            return false;
        }

        return true;
    }

    bool _BBS_3MF_Exporter::_add_assembly_tree_file_to_archive(mz_zip_archive& archive, const Model& model)
    {
        const AssemblyTreeData &tree = model.get_assembly_tree_data();
        const std::string json = tree.empty() ? model.get_assembly_tree_json_str() : tree.to_json_string();
        if (json.empty())
            return true;
        if (!mz_zip_writer_add_mem(&archive, ASSEMBLY_TREE_FILE.c_str(), json.data(), json.size(), MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add assembly_tree.json to archive");
            return false;
        }
        return true;
    }

    bool _BBS_3MF_Exporter::_add_assembly_steps_json_file_to_archive(mz_zip_archive& archive, const Model& model)
    {
        const AssemblyStepsTreeData &steps = model.get_assembly_steps_tree_data();
        const std::string json = steps.empty() ? model.get_assembly_steps_json_str() : steps.to_json_string();
        if (json.empty())
            return true;
        if (!mz_zip_writer_add_mem(&archive, ASSEMBLY_STEP_JSON_FILE.c_str(), json.data(), json.size(), MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add assembly_step.json to archive");
            return false;
        }
        return true;
    }

    bool _BBS_3MF_Exporter::_add_assembly_model_file_to_archive(mz_zip_archive& archive, const Model& model)
    {
        const std::string &json = model.get_assembly_model_json_str();
        if (json.empty())
            return true;
        if (!mz_zip_writer_add_mem(&archive, ASSEMBLY_MODEL_FILE.c_str(), json.data(), json.size(), MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add assembly_model.json to archive");
            return false;
        }
        return true;
    }

    bool _BBS_3MF_Exporter::_add_creality_config_file_to_archive(mz_zip_archive& archive, const DynamicPrintConfig& config)
    {
        /*
        nlohmann::json j;
        j["version"] = std::string(CREALITYPRINT_VERSION);
        j["stage_version"] = std::string(PROJECT_VERSION_EXTRA);
        std::string out    = j.dump();
        if (!mz_zip_writer_add_mem(&archive, CREALITY_CONFIG_FILE.c_str(), (const void*) out.data(), out.length(),
                                   MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add creality config file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__
                                     << boost::format(", store  creality config to 3mf,  length %1%, failed\n") % out.length();
            return false;
        }*/

        std::stringstream stream;
        // Store mesh transformation in full precision, as the volumes are stored transformed and they need to be transformed back
        // when loaded as accurately as possible.
        stream << std::setprecision(std::numeric_limits<double>::max_digits10);
        stream << std::setiosflags(std::ios::fixed) << std::setprecision(2);
        stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
        stream << "<" << CONFIG_TAG << ">\n";

        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\""
               << "Company"
               << "\" " << VALUE_ATTR << "=\"" << std::string(SLIC3R_APP_KEY) << "\"/>\n";
        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\""
               << "Application"
               << "\" " << VALUE_ATTR << "=\"" << appName3mf << "\"/>\n";
        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\""
               << "AppVersion"
               << "\" " << VALUE_ATTR << "=\"" << std::string(CREALITYPRINT_VERSION) << "\"/>\n";
        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\""
               << "AppStage"
               << "\" " << VALUE_ATTR << "=\"" << std::string(PROJECT_VERSION_EXTRA) << "\"/>\n";
        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\""
               << "FileVersion"
               << "\" " << VALUE_ATTR << "=\"" << fileVersion3mf << "\"/>\n";

        std::string file_type_3mf = fileType3mf;
        if(config.has("Application"))
        {
            const Slic3r::ConfigOptionString* application = config.opt<Slic3r::ConfigOptionString>("Application");
            if(application)
                file_type_3mf = application->value;
        }

        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\""
               << "FileType"
               << "\" " << VALUE_ATTR << "=\"" << file_type_3mf.c_str() << "\"/>\n";
        std::string profile_version_3mf;
        if (config.has("printer_profile_version")) {
            const Slic3r::ConfigOptionString* profile_version = config.opt<Slic3r::ConfigOptionString>("printer_profile_version");
            if (profile_version)
                profile_version_3mf = profile_version->value;
        }
        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\""
               << "ProfileVersion"
               << "\" " << VALUE_ATTR << "=\"" << profile_version_3mf.c_str() << "\"/>\n";
        std::string date = Slic3r::Utils::utc_timestamp(Slic3r::Utils::get_current_time_utc());
        // keep only the date part of the string
        date = date.substr(0, 10);
        stream << "    <" << METADATA_TAG << " " << KEY_ATTR << "=\""
               << "CreationDate"
               << "\" " << VALUE_ATTR << "=\"" << date << "\"/>\n";

        stream << "</" << CONFIG_TAG << ">\n";

        std::string out = stream.str();

        if (!mz_zip_writer_add_mem(&archive, CREALITY_CONFIG_FILE.c_str(), (const void*) out.data(), out.length(),
                                   MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add model config file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__
                                     << boost::format(", store  slice-info to 3mf,  length %1%, failed\n") % out.length();
            return false;
        }

        return true;
    }
    bool _BBS_3MF_Exporter::_add_gcode_file_to_archive(mz_zip_archive& archive, const Model& model, PlateDataPtrs& plate_data_list, Export3mfProgressFn proFn)
{
    bool result = true;
    bool cb_cancel = false;

    PlateDataPtrs plate_data_list2;
    for (unsigned int i = 0; i < (unsigned int)plate_data_list.size(); ++i)
    {
        if (proFn) {
            proFn(EXPORT_STAGE_ADD_GCODE, i, plate_data_list.size(), cb_cancel);
            if (cb_cancel)
                return false;
        }

        PlateData* plate_data = plate_data_list[i];
        if (!plate_data->gcode_file.empty() && plate_data->is_sliced_valid && boost::filesystem::exists(plate_data->gcode_file)) {
            plate_data_list2.push_back(plate_data);
        }
    }

    boost::mutex mutex;
    tbb::parallel_for(tbb::blocked_range<size_t>(0, plate_data_list2.size(), 1), [this, &plate_data_list2, &root_archive = archive, &mutex, &result](const tbb::blocked_range<size_t>& range) {
        for (int i = range.begin(); i < range.end(); ++i) {
            PlateData* plate_data = plate_data_list2[i];
            auto src_gcode_file = plate_data->gcode_file;
            std::string gcode_in_3mf = (boost::format(GCODE_FILE_FORMAT) % (plate_data->plate_index + 1)).str();

            plate_data->gcode_file = gcode_in_3mf;
            mz_zip_archive archive;
            mz_zip_writer_staged_context context;
            mz_zip_zero_struct(&archive);
            mz_zip_writer_init_heap(&archive, 0, 1024 * 1024);
            {
                mz_zip_writer_add_staged_open(&archive, &context, gcode_in_3mf.c_str(), m_zip64 ? (uint64_t(1) << 30) * 16 : (uint64_t(1) << 32) - 1, nullptr, nullptr, 0,
                    MZ_DEFAULT_COMPRESSION, nullptr, 0, nullptr, 0);
                boost::filesystem::path src_gcode_path(src_gcode_file);
                if (!boost::filesystem::exists(src_gcode_path)) {
                    BOOST_LOG_TRIVIAL(error) << "Gcode is missing, filename = " << src_gcode_file;
                    result = false;
                }
                boost::filesystem::ifstream ifs(src_gcode_file, std::ios::binary);
                std::string buf(64 * 1024, 0);
                while (ifs) {
                    ifs.read(buf.data(), buf.size());
                    mz_zip_writer_add_staged_data(&context, buf.data(), ifs.gcount());
                }
                mz_zip_writer_add_staged_finish(&context);
            }
            void *ppBuf; size_t pSize;
            mz_zip_writer_finalize_heap_archive(&archive, &ppBuf, &pSize);
            mz_zip_writer_end(&archive);
            mz_zip_zero_struct(&archive);
            mz_zip_reader_init_mem(&archive, ppBuf, pSize, 0);
            {
                boost::unique_lock l(mutex);
                mz_zip_writer_add_from_zip_reader(&root_archive, &archive, 0);
            }
            mz_zip_reader_end(&archive);
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format(", store  %1% to 3mf %2%\n") % src_gcode_file % gcode_in_3mf;
        }
    });
    return result;
}

bool _BBS_3MF_Exporter::_add_custom_gcode_per_print_z_file_to_archive(mz_zip_archive& archive, Model& model, const DynamicPrintConfig* config)
{
    //BBS: add plate tree related logic
    std::string out = "";
    bool has_custom_gcode = false;
    pt::ptree tree;
    pt::ptree& main_tree = tree.add("custom_gcodes_per_layer", "");
    for (auto custom_gcodes : model.plates_custom_gcodes) {
            has_custom_gcode = true;
            pt::ptree& plate_tree = main_tree.add("plate", "");
            pt::ptree& plate_idx_tree = plate_tree.add("plate_info", "");
            plate_idx_tree.put("<xmlattr>.id", custom_gcodes.first + 1);

            // store data of custom_gcode_per_print_z
            for (const CustomGCode::Item& code : custom_gcodes.second.gcodes) {
                pt::ptree& code_tree = plate_tree.add("layer", "");
                code_tree.put("<xmlattr>.top_z", code.print_z);
                code_tree.put("<xmlattr>.type", static_cast<int>(code.type));
                code_tree.put("<xmlattr>.extruder", code.extruder);
                code_tree.put("<xmlattr>.color", code.color);
                code_tree.put("<xmlattr>.extra", code.extra);

                //BBS
                std::string gcode = //code.type == CustomGCode::ColorChange ? config->opt_string("color_change_gcode")    :
                    code.type == CustomGCode::PausePrint ? config->opt_string("machine_pause_gcode") :
                    code.type == CustomGCode::Template ? config->opt_string("template_custom_gcode") :
                    code.type == CustomGCode::ToolChange ? "tool_change" : code.extra;
                code_tree.put("<xmlattr>.gcode", gcode);
            }

            pt::ptree& mode_tree = plate_tree.add("mode", "");
            // store mode of a custom_gcode_per_print_z
            mode_tree.put("<xmlattr>.value", custom_gcodes.second.mode == CustomGCode::Mode::SingleExtruder ? CustomGCode::SingleExtruderMode :
                custom_gcodes.second.mode == CustomGCode::Mode::MultiAsSingle ? CustomGCode::MultiAsSingleMode :
                CustomGCode::MultiExtruderMode);

    }
    if (has_custom_gcode) {
        std::ostringstream oss;
        boost::property_tree::write_xml(oss, tree);
        out = oss.str();

        // Post processing("beautification") of the output string
        boost::replace_all(out, "><", ">\n<");
    }

    if (!out.empty()) {
        if (!mz_zip_writer_add_mem(&archive, CUSTOM_GCODE_PER_PRINT_Z_FILE.c_str(), (const void*)out.data(), out.length(), MZ_DEFAULT_COMPRESSION)) {
            add_error("Unable to add custom Gcodes per print_z file to archive");
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ":" << __LINE__ << boost::format(", Unable to add custom Gcodes per print_z file to archive\n");
            return false;
        }
    }

    return true;
}

bool _BBS_3MF_Exporter::_add_auxiliary_dir_to_archive(mz_zip_archive &archive, const std::string &aux_dir, PackingTemporaryData &data)
{
    bool result = true;

    if (aux_dir.empty()) {
        //no accessory directories
        return result;
    }

    boost::filesystem::path dir = boost::filesystem::path(aux_dir);
    if (!boost::filesystem::exists(dir))
    {
        //no accessory directories
        return result;
    }

    static std::string const nocomp_exts[] = {".png", ".jpg", ".mp4", ".jpeg"};
    std::deque<boost::filesystem::path> directories({dir});
    int root_dir_len = dir.string().length() + 1;
    //boost file access
    while (!directories.empty()) {
        boost::system::error_code ec;
        boost::filesystem::directory_iterator iterator(directories.front(), ec);
        directories.pop_front();
        if (ec) continue;
        for (; iterator != end(iterator); iterator.increment(ec))
        {
            if (ec) break;
            auto dir_entry = *iterator;
            std::string src_file;
            std::string dst_in_3mf;
            if (boost::filesystem::is_directory(dir_entry.path(), ec))
            {
                directories.push_back(dir_entry.path());
                continue;
            }
            if (boost::filesystem::is_regular_file(dir_entry.path(), ec) && !m_skip_auxiliary)
            {
                src_file = dir_entry.path().string();
                dst_in_3mf = dir_entry.path().string();
                dst_in_3mf.replace(0, root_dir_len, AUXILIARY_DIR);
                std::replace(dst_in_3mf.begin(), dst_in_3mf.end(), '\\', '/');
                if (_3MF_COVER_FILE.compare(1, _3MF_COVER_FILE.length() - 1, dst_in_3mf) == 0) {
                    data._3mf_thumbnail = dst_in_3mf;
                } else if (m_thumbnail_small.compare(1, m_thumbnail_small.length() - 1, dst_in_3mf) == 0) {
                    data._3mf_printer_thumbnail_small = dst_in_3mf;
                    if (m_thumbnail_middle == m_thumbnail_small) data._3mf_printer_thumbnail_middle = dst_in_3mf;
                } else if (m_thumbnail_middle.compare(1, m_thumbnail_middle.length() - 1, dst_in_3mf) == 0) {
                    data._3mf_printer_thumbnail_middle = dst_in_3mf;
                }
                result &= _add_file_to_archive(archive, dst_in_3mf, src_file);
            }
        }
    }

    return result;
}

// Perform conversions based on the config values available.
//FIXME provide a version of PrusaSlicer that stored the project file (3MF).
static void handle_legacy_project_loaded(unsigned int version_project_file, DynamicPrintConfig& config)
{
    if (! config.has("brim_object_gap")) {
        if (auto *opt_elephant_foot   = config.option<ConfigOptionFloat>("elefant_foot_compensation", false); opt_elephant_foot) {
            // Conversion from older PrusaSlicer which applied brim separation equal to elephant foot compensation.
            auto *opt_brim_separation = config.option<ConfigOptionFloat>("brim_object_gap", true);
            opt_brim_separation->value = opt_elephant_foot->value;
        }
    }
}

// 更新单个文件的修改时间（兼容所有Boost版本）
bool update_file_modification_time(const fs::path& file_path, const std::time_t& new_time) {
    try {
        if (fs::exists(file_path) && (fs::is_regular_file(file_path)|| fs::is_directory(file_path))) {
            fs::last_write_time(file_path, new_time);
            return true;
        }

        // 直接使用std::time_t作为时间类型（旧版本Boost兼容方式）
        
        return false;
    }
    catch (const fs::filesystem_error& e) {
        std::cerr << "操作失败 (" << file_path << "): " << e.what() << std::endl;
        return false;
    }
}

// 递归更新文件夹内所有文件
void recursive_update_directory(const fs::path& dir_path, const std::time_t& new_time, 
                               int& updated_count, int& error_count) {
    try {
        if (!fs::exists(dir_path) || !fs::is_directory(dir_path)) {
            std::cerr << "无效文件夹: " << dir_path << std::endl;
            return;
        }

        // 兼容旧版本的目录迭代方式
        fs::directory_iterator end_iter;
        for (fs::directory_iterator iter(dir_path); iter != end_iter; ++iter) {
            try {
                if (fs::is_directory(iter->status())) {
                    update_file_modification_time(iter->path(), new_time);
                    recursive_update_directory(iter->path(), new_time, updated_count, error_count);
                }
                else if (fs::is_regular_file(iter->status())) {
                    if (update_file_modification_time(iter->path(), new_time)) {
                        updated_count++;
                        std::cout << "已更新: " << iter->path() << std::endl;
                    } else {
                        error_count++;
                    }
                }
            }
            catch (const fs::filesystem_error& e) {
                std::cerr << "处理失败 (" << iter->path() << "): " << e.what() << std::endl;
                error_count++;
            }
        }
    }
    catch (const fs::filesystem_error& e) {
        std::cerr << "文件夹操作失败: " << e.what() << std::endl;
        error_count++;
    }
}
#if defined(SLIC3R_BACKUP_DISPATCH_TESTING)
// Defined only by the native regression executable which compiles this exact
// worker. Production builds have no hook, exported test API or scheduler.
void backup_dispatch_test_checkpoint(unsigned phase);
#endif

// backup backgroud thread to dispatch tasks and coperate with ui thread
class _BBS_Backup_Manager
{
public:
    static _BBS_Backup_Manager& get() {
        static _BBS_Backup_Manager m;
        return m;
    }

    void set_post_callback(std::function<void(int)> c) {
        boost::lock_guard lock(m_mutex);
        m_post_callback = c;
    }

    void run_ui_tasks() {
        std::deque<Task> tasks;
        {
            boost::lock_guard lock(m_mutex);
            std::swap(tasks, m_ui_tasks);
        }
        for (auto& t : tasks)
        {
            process_ui_task(t);
        }
    }

    void push_object_gaurd(ModelObject& object) {
        m_gaurd_objects.push_back(std::make_pair(&object, 0));
    }

    void pop_object_gaurd() {
        auto object = m_gaurd_objects.back();
        m_gaurd_objects.pop_back();
        if (object.second)
            add_object_mesh(*object.first);
    }

    void add_object_mesh(ModelObject& object) {
        for (auto& g : m_gaurd_objects) {
            if (g.first == &object) {
                ++g.second;
                return;
            }
        }

        // clone object
        auto model = object.get_model();
        m_backup_dir = model->get_backup_path();
        m_next_flush_time = boost::get_system_time() + boost::posix_time::minutes(20);
        auto o = m_temp_model.add_object(object);
        int backup_id = model->get_object_backup_id(object);
        push_task({ AddObject, (size_t) backup_id, object.get_model()->get_backup_path(), o, 1 });
    }

    // A backup .3mf references separate object archives. Painting can publish
    // newer facet annotations after the last AddObject clone, even when the
    // geometry has not changed. Refresh at most one stale object per timer
    // tick, using the existing worker and without advancing the backup cursor.
    bool paint_meshes_ready(Model& model)
    {
        if (!model.is_need_backup()) return true;
        const auto path = model.get_backup_path();
        for (ModelObject* object : model.objects) {
            if (!object || object->volumes.empty() || object->instances.empty()) continue;
            const auto key = std::make_pair(path, size_t(model.get_object_backup_id(*object)));
            const auto saved = m_painted_meshes.find(key);
            const auto current = paint_stamps(*object);
            if (saved == m_painted_meshes.end() && current.empty()) continue;
            if (!current.empty() && saved != m_painted_meshes.end() && saved->second == current) {
                boost::system::error_code ec;
                if (boost::filesystem::is_regular_file(path + "/3D/Objects/object_" +
                        std::to_string(key.second) + ".model", ec)) continue;
            }
            add_object_mesh(*object);
            return false;
        }
        return true;
    }

    void remove_object_mesh(ModelObject& object) {
        push_task({ RemoveObject, object.id().id, object.get_model()->get_backup_path() });
    }

    void backup_soon() {
        boost::lock_guard lock(m_mutex);
        m_other_changes_backup = true;
        m_tasks.push_back({ Backup, 0, std::string(), nullptr, ++m_task_seq });
        m_cond.notify_all();
    }

    void remove_backup(Model& model, bool removeAll) {
        BOOST_LOG_TRIVIAL(info)
            << "remove_backup " << model.get_backup_path() << ", " << removeAll;
        std::deque<Task>   canceled_tasks;
        boost::unique_lock lock(m_mutex);
        if (removeAll && model.is_need_backup()) {
            // running task may not be canceled
            for (auto & t : m_ui_tasks)
                canceled_tasks.push_back(t);
            for (auto & t : m_tasks)
                canceled_tasks.push_back(t);
            m_ui_tasks.clear();
            m_tasks.clear();
        }
        m_tasks.push_back({ RemoveBackup, model.id().id, model.get_backup_path(), nullptr, removeAll });
        ++m_task_seq;
        if (model.is_need_backup()) {
            m_other_changes = false;
            m_other_changes_backup = false;
        }
        m_cond.notify_all();
        lock.unlock();
        for (auto& t : canceled_tasks) {
            process_ui_task(t, true);
        }
        m_backup_dir = "";
    }

    void set_interval(long n) {
        boost::lock_guard lock(m_mutex);
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " entry, and last interval is: " << m_interval;
        m_next_backup -= boost::posix_time::seconds(m_interval);
        m_interval = n;
        m_next_backup += boost::posix_time::seconds(m_interval);
        m_cond.notify_all();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " exit, and new interval is: " << m_interval;
    }

    void put_other_changes()
    {
        BOOST_LOG_TRIVIAL(info) << "put_other_changes";
        m_other_changes        = true;
        m_other_changes_backup = true;
    }

    void clear_other_changes(bool backup)
    {
        if (backup)
            m_other_changes_backup = false;
        else
            m_other_changes = false;
    }

    bool has_other_changes(bool backup)
    {
        return backup ? m_other_changes_backup : m_other_changes;
    }

private:
    // The object clone retains annotation timestamps but has new object IDs.
    // Only retain stamps for painted archives, including a failed replacement
    // (empty stamps). Erasing the last mark must also refresh the archive.
    using PaintStamps = std::vector<std::array<uint64_t, 4>>;
    std::map<std::pair<std::string, size_t>, PaintStamps> m_painted_meshes; // UI thread
    static PaintStamps paint_stamps(const ModelObject& object)
    {
        PaintStamps result;
        if (std::none_of(object.volumes.begin(), object.volumes.end(), [](const ModelVolume* v) {
            return v && (!v->mmu_segmentation_facets.empty() || !v->supported_facets.empty() ||
                         !v->seam_facets.empty() || !v->fuzzy_skin_facets.empty());
        })) return result;
        result.reserve(object.volumes.size());
        for (const ModelVolume* v : object.volumes)
            if (v) result.push_back({v->mmu_segmentation_facets.timestamp(), v->supported_facets.timestamp(),
                                     v->seam_facets.timestamp(), v->fuzzy_skin_facets.timestamp()});
        return result;
    }

    enum TaskType {
        None,
        Backup, // this task is working as response in ui thread
        AddObject,
        RemoveObject,
        RemoveBackup,
        Exit
    };
    std::string m_backup_dir = "";
    boost::system_time m_next_flush_time;
    struct Task {
        TaskType type;
        size_t id = 0;
        std::string path;
        ModelObject* object = nullptr;
        union {
        size_t delay = 0; // delay sequence, only last task is delayed
        size_t sequence;
        bool removeAll;
        };
        bool mesh_saved = false;
        friend bool operator==(Task const& l, Task const& r) {
            return l.type == r.type && l.id == r.id;
        }
        std::string to_string() const {
            constexpr char const *type_names[] = {"None",
                                                  "Backup",
                                                  "AddObject",
                                                  "RemoveObject",
                                                  "RemoveBackup",
                                                  "Exit"};
            std::ostringstream os;
            os << "{ type:" << type_names[type] << ", id:" << id
               << ", path:" << path
               << ", object:" << (object ? object->id().id : 0) << ", extra:" << delay << "}";
            return os.str();
        }
    };

    struct timer {
        timer(char const * msg) : msg(msg), start(boost::posix_time::microsec_clock::universal_time()) { }
        ~timer() {
#ifdef __WIN32__
            auto end = boost::posix_time::microsec_clock::universal_time();
            int duration = (int)(end - start).total_milliseconds();
            char buf[20];
            OutputDebugStringA(msg);
            OutputDebugStringA(": ");
            OutputDebugStringA(itoa(duration, buf, 10));
            OutputDebugStringA("\n");
#endif
        }
        char const* msg;
        boost::posix_time::ptime start;
    };
private:
    _BBS_Backup_Manager() {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " inital and interval = " << m_interval;
        m_next_backup = boost::get_system_time() + boost::posix_time::seconds(m_interval);
        boost::unique_lock lock(m_mutex);
        m_thread = std::move(boost::thread(boost::ref(*this)));
    }

    ~_BBS_Backup_Manager() {
        push_task({Exit});
        m_thread.join();
    }

    void push_task(Task const & t) {
        boost::unique_lock lock(m_mutex);
        if (t.delay && !m_tasks.empty() && m_tasks.back() == t) {
            auto t2 = m_tasks.back();
            m_tasks.back() = t;
            m_tasks.back().delay = t2.delay + 1;
            m_cond.notify_all();
            lock.unlock();
            process_ui_task(t2);
        }
        else {
            m_tasks.push_back(t);
            ++m_task_seq;
            m_cond.notify_all();
        }
    }

    void process_ui_task(Task& t, bool canceled = false) {
        BOOST_LOG_TRIVIAL(info) << "process_ui_task" << t.to_string() << " and interval = " << m_interval;
        switch (t.type) {
            case Backup: {
                if (canceled)
                    break;
                std::function<void(int)> callback;
                boost::unique_lock lock(m_mutex);
                if (m_task_seq != t.sequence) {
                    if (find(m_tasks.begin(), m_tasks.end(), Task{ Backup }) == m_tasks.end()) {
                        t.sequence = ++m_task_seq; // may has pending tasks, retry later
                        m_tasks.push_back(t);
                        m_cond.notify_all();
                    }
                    break;
                }
                callback = m_post_callback;
                lock.unlock();
                {
                    timer t("backup cost");
                    try {
#if !AUTO_CONVERT_3MF
                        if (callback) callback(1);
#endif
                    } catch (...) {}
                }
                // Only the successful UI export acknowledges the backup via
                // Plater::up_to_date(true, true). Deferred and failed work stays dirty.
                break;
            }
            case AddObject:
                if (!canceled) {
                    const auto key = std::make_pair(t.path, t.id);
                    auto stamps = paint_stamps(*t.object);
                    if (t.mesh_saved) {
                        if (stamps.empty()) m_painted_meshes.erase(key);
                        else m_painted_meshes[key] = std::move(stamps);
                    } else if (!stamps.empty() || m_painted_meshes.count(key))
                        m_painted_meshes[key].clear();
                }
                m_temp_model.delete_object(t.object);
                break;
            case RemoveBackup:
                for (auto it = m_painted_meshes.begin(); it != m_painted_meshes.end(); )
                    if (it->first.first == t.path) it = m_painted_meshes.erase(it);
                    else ++it;
                if (t.removeAll) {
                    try {
                        boost::filesystem::remove(t.path + "/lock.txt");
                        boost::filesystem::remove_all(t.path);
                        BOOST_LOG_TRIVIAL(info) << "process_ui_task: remove all of backup path " << t.path;
                    } catch (std::exception &ex) {
                        BOOST_LOG_TRIVIAL(error) << "process_ui_task: failed to remove backup path" << t.path << ": " << ex.what();
                    }
                }
                break;
        }
    }

    void process_task(Task& t) {
        BOOST_LOG_TRIVIAL(info) << "process_task" << t.to_string() << " and interval = " << m_interval;
        switch (t.type) {
            case Backup:
                // do it in response
                break;
            case AddObject: {
                {
                    CNumericLocalesSetter locales_setter;
                    _BBS_3MF_Exporter     e;
                    t.mesh_saved = e.save_object_mesh(t.path, *t.object, (int) t.id);
                    // response to delete cloned object
                }
                break;
            }
            case RemoveObject: {
                boost::system::error_code ec;
                boost::filesystem::remove(t.path + "/mesh_" + boost::lexical_cast<std::string>(t.id) + ".xml", ec);
                t.type = None;
                break;
            }
            case RemoveBackup: {
                try {
                    boost::system::error_code ec;
                    boost::filesystem::remove(t.path + "/.3mf", ec);
                    // We Saved with SplitModel now, so we can safe delete these sub models.
                    boost::filesystem::remove_all(t.path + "/3D/Objects");
                    boost::filesystem::create_directory(t.path + "/3D/Objects");
                }
                catch (...) {}
            }
        }
    }

public:
    void operator()() {
        boost::unique_lock lock(m_mutex);
        while (true)
        {
            while (m_tasks.empty()) {
                if (m_interval > 0)
                    m_cond.timed_wait(lock, m_next_backup);
                else
                    m_cond.wait(lock);
                if (m_interval > 0 && boost::get_system_time() > m_next_backup) {
                    m_tasks.push_back({ Backup, 0, std::string(), nullptr, ++m_task_seq });
                    m_next_backup += boost::posix_time::seconds(m_interval);
                    // Maybe wakeup from power sleep
                    if (m_next_backup < boost::get_system_time())
                        m_next_backup = boost::get_system_time() + boost::posix_time::seconds(m_interval);
                }
                if (m_interval > 0 && boost::get_system_time() > m_next_flush_time)
                {
                    if(m_backup_dir!="")
                    {
                        int sucessed=0;
                        int failed=0;
                        std::time_t new_time = std::time(nullptr);
                        recursive_update_directory(m_backup_dir,new_time,sucessed,failed);
                    }
                    m_next_flush_time = boost::get_system_time() + boost::posix_time::minutes(20);
                }
                
            }
            Task t = m_tasks.front();
            if (t.type == Exit) break;
            if (t.object && t.delay) {
                if (!delay_task(t, lock))
                    continue;
            }
            m_tasks.pop_front();
            lock.unlock();
#if defined(SLIC3R_BACKUP_DISPATCH_TESTING)
            backup_dispatch_test_checkpoint(0);
#endif
            process_task(t);
            lock.lock();
            // Unregistration may have completed while background I/O released
            // m_mutex. Read the current target only after reacquiring it, and
            // keep notification serialized with set_post_callback().
            auto callback = m_post_callback;
            if (t.type > None) {
                m_ui_tasks.push_back(t);
                // Use the callback as it is now, not a copy taken before process_task(): the main
                // frame clears it in MainFrame::shutdown() before it is destroyed, and calling an
                // older copy would post an event to the destroyed frame.
                if (m_ui_tasks.size() == 1 && m_post_callback)
                    m_post_callback(0);
            }
#if defined(SLIC3R_BACKUP_DISPATCH_TESTING)
            backup_dispatch_test_checkpoint(1);
#endif
        }
    }

    bool delay_task(Task& t, boost::unique_lock<boost::mutex> & lock) {
        // delay last task for 3 seconds after last modify
        auto now = boost::get_system_time();
        auto delay_expire = now + boost::posix_time::seconds(10); // must not delay over this time
        auto wait = now + boost::posix_time::seconds(3);
        while (true) {
            m_cond.timed_wait(lock, wait);
            // Only delay when it's the only-one task
            if (m_tasks.size() != 1 || m_tasks.front().delay == t.delay)
                break;
            t.delay = m_tasks.front().delay;
            now = boost::get_system_time();
            if (now >= delay_expire)
                break;
            wait = now + boost::posix_time::seconds(3);
            if (wait > delay_expire)
                wait = delay_expire;
        };
        // task maybe canceled
        if (m_tasks.empty())
            return false;
        t = m_tasks.front();
        return true;
    }

private:
    boost::mutex m_mutex;
    boost::condition_variable m_cond;
    std::deque<Task> m_tasks;
    std::deque<Task> m_ui_tasks;
    size_t m_task_seq = 0;
    // param 0: should call run_ui_tasks
    // param 1: should backup current project
    std::function<void(int)> m_post_callback;
    long m_interval = 1 * 60;
    boost::system_time m_next_backup;
    Model m_temp_model; // visit only in main thread
    bool m_other_changes = false; // visit only in main thread
    bool m_other_changes_backup = false; // visit only in main thread
    std::vector<std::pair<ModelObject*, size_t>> m_gaurd_objects;
    boost::thread m_thread;
};


//BBS: add plate data list related logic
bool load_bbs_3mf(const char* path, DynamicPrintConfig* config, ConfigSubstitutionContext* config_substitutions, Model* model, PlateDataPtrs* plate_data_list, std::vector<Preset*>* project_presets,
                    bool* is_bbl_3mf, Semver* file_version, Import3mfProgressFn proFn, LoadStrategy strategy, BBLProject *project, int plate_id,
                    ColorGroupMap *color_groups, VolumeColorBindings *volume_colors, LegacyProjectRecovery *recovery, ModelOnlyFilamentMap *model_filaments)
{
    DEFINE_PERFORMANCE_TEST("Loading File");
    if (path == nullptr || config == nullptr || model == nullptr)
        return false;

    // All import should use "C" locales for number formatting.
    CNumericLocalesSetter locales_setter;
    if (model_filaments)
        *model_filaments = {};
    _BBS_3MF_Importer importer(model_filaments);
    bool res = importer.load_model_from_file(path, *model, *plate_data_list, *project_presets, *config, *config_substitutions, strategy, *is_bbl_3mf, *file_version, proFn, project, plate_id);
    importer.log_errors();
    if (res && color_groups != nullptr) *color_groups = importer.color_groups();
    if (res && volume_colors != nullptr) *volume_colors = importer.volume_colors();
    if (res && recovery != nullptr) *recovery = importer.take_recovery();
    //BBS: remove legacy project logic currently
    //handle_legacy_project_loaded(importer.version(), *config);
    return res;
}

bool bbs_is_creality_3mf(const char *path)
{
    if (path == nullptr)
        return false;

    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    if (!open_zip_reader(&archive, path))
        return false;

    struct ZipReaderCloser {
        mz_zip_archive *archive;
        ~ZipReaderCloser() { close_zip_reader(archive); }
    } closer { &archive };

    const Creality3MFConfigInfo info = read_creality_3mf_config_from_archive(archive);
    return info.has_config && info.is_creality;
}

std::string bbs_3mf_get_thumbnail(const char *path)
{
    _BBS_3MF_Importer importer;
    std::string data;
    bool res = importer.get_thumbnail(path, data);
    if (!res) importer.log_errors();
    return data;
}

bool load_gcode_3mf_from_stream(std::istream &data, DynamicPrintConfig *config, Model *model, PlateDataPtrs *plate_data_list, Semver *file_version)
{
    CNumericLocalesSetter locales_setter;
    _BBS_3MF_Importer     importer;
    bool res = importer.load_gcode_3mf_from_stream(data, *model, *plate_data_list, *config, *file_version);
    importer.log_errors();
    return res;
}

#if defined(SLIC3R_BACKUP_DISPATCH_TESTING)
bool backup_dispatch_test_paint_meshes_ready(Model& model)
{
    return _BBS_Backup_Manager::get().paint_meshes_ready(model);
}
#endif

bool store_bbs_3mf(StoreParams& store_params)
{
    // All export should use "C" locales for number formatting.
    CNumericLocalesSetter locales_setter;

    if (store_params.path == nullptr || store_params.model == nullptr)
        return false;

    if ((store_params.strategy & SaveStrategy::Backup) &&
        !_BBS_Backup_Manager::get().paint_meshes_ready(*store_params.model))
        return false;

    _BBS_3MF_Exporter exporter;
    bool res = exporter.save_model_to_file(store_params);
    if (!res)
        exporter.log_errors();

    return res;
}

bool CxCloud_store_gcode(const CxCloudGcodeStoreParameter& paramter)
{
	// All export should use "C" locales for number formatting.
	CNumericLocalesSetter locales_setter;
	return _BBS_3MF_Exporter().CxCloud_save_gcode_3mf(paramter);
}

//BBS: release plate data list
void release_PlateData_list(PlateDataPtrs& plate_data_list)
{
    //clear
    for (unsigned int i = 0; i < plate_data_list.size(); i++)
    {
        delete plate_data_list[i];
    }
    plate_data_list.clear();

    return;
}

// backup interface

void save_object_mesh(ModelObject& object)
{
    if (!object.get_model() || !object.get_model()->is_need_backup())
        return;
    if (object.volumes.empty() || object.instances.empty())
        return;
    _BBS_Backup_Manager::get().add_object_mesh(object);
}

void delete_object_mesh(ModelObject& object)
{
    // not really remove
    // _BBS_Backup_Manager::get().remove_object_mesh(object);
}

void backup_soon()
{
    _BBS_Backup_Manager::get().backup_soon();
}

void remove_backup(Model& model, bool removeAll)
{
    _BBS_Backup_Manager::get().remove_backup(model, removeAll);
}

void set_backup_interval(long interval)
{
    _BBS_Backup_Manager::get().set_interval(interval);
}

void set_backup_callback(std::function<void(int)> callback)
{
    _BBS_Backup_Manager::get().set_post_callback(callback);
}

void run_backup_ui_tasks()
{
    _BBS_Backup_Manager::get().run_ui_tasks();
}

bool has_restore_data(std::string & path, std::string& origin)
{
    if (path.empty()) {
        origin = "<lock>";
        return false;
    }
    if (boost::filesystem::exists(path + "/lock.txt")) {
        std::string pid;
        load_string_file(path + "/lock.txt", pid);
        try {
            if (get_process_name(boost::lexical_cast<int>(pid)) ==
                get_process_name(0)) {
                origin = "<lock>";
                return false;
            }
        }
        catch (...) {
            return false;
        }
    }
    std::string file3mf = path + "/.3mf";
    if (!boost::filesystem::exists(file3mf))
        return false;
    try {
        if (boost::filesystem::exists(path + "/origin.txt"))
            load_string_file(path + "/origin.txt", origin);
    }
    catch (...) {
    }
    path = file3mf;
    return true;
}

void put_other_changes()
{
    _BBS_Backup_Manager::get().put_other_changes();
}

void clear_other_changes(bool backup)
{
    _BBS_Backup_Manager::get().clear_other_changes(backup);
}

bool has_other_changes(bool backup)
{
    return _BBS_Backup_Manager::get().has_other_changes(backup);
}

bool check_3mf_model_config(const std::string& filename)
{
    _BBS_3MF_Importer importer;
     return importer.check_3mf_model_config(filename);
}


SaveObjectGaurd::SaveObjectGaurd(ModelObject& object)
{
    _BBS_Backup_Manager::get().push_object_gaurd(object);
}

SaveObjectGaurd::~SaveObjectGaurd()
{
    _BBS_Backup_Manager::get().pop_object_gaurd();
}

namespace{

// Conversion with bidirectional map
// F .. first, S .. second
template<typename F, typename S>
F bimap_cvt(const boost::bimap<F, S> &bmap, S s, const F & def_value) {
    const auto &map = bmap.right;
    auto found_item = map.find(s);

    // only for back and forward compatibility
    assert(found_item != map.end()); 
    if (found_item == map.end())
        return def_value;

    return found_item->second;
}

template<typename F, typename S> 
S bimap_cvt(const boost::bimap<F, S> &bmap, F f, const S &def_value)
{
    const auto &map = bmap.left;
    auto found_item = map.find(f);

    // only for back and forward compatibility
    assert(found_item != map.end());
    if (found_item == map.end())
        return def_value;

    return found_item->second;
}

} // namespace

/// <summary>
/// TextConfiguration serialization
/// </summary>
const TextConfigurationSerialization::TypeToName TextConfigurationSerialization::type_to_name =
    boost::assign::list_of<TypeToName::relation>
    (EmbossStyle::Type::file_path, "file_name")
    (EmbossStyle::Type::wx_win_font_descr, "wxFontDescriptor_Windows")
    (EmbossStyle::Type::wx_lin_font_descr, "wxFontDescriptor_Linux")
    (EmbossStyle::Type::wx_mac_font_descr, "wxFontDescriptor_MacOsX");

const TextConfigurationSerialization::HorizontalAlignToName TextConfigurationSerialization::horizontal_align_to_name =
    boost::assign::list_of<HorizontalAlignToName::relation>
    (FontProp::HorizontalAlign::left, "left")
    (FontProp::HorizontalAlign::center, "center")
    (FontProp::HorizontalAlign::right, "right");

const TextConfigurationSerialization::VerticalAlignToName TextConfigurationSerialization::vertical_align_to_name =
    boost::assign::list_of<VerticalAlignToName::relation>
    (FontProp::VerticalAlign::top, "top")
    (FontProp::VerticalAlign::center, "middle")
    (FontProp::VerticalAlign::bottom, "bottom");


void TextConfigurationSerialization::to_xml(std::stringstream &stream, const TextConfiguration &tc)
{
    stream << "   <" << TEXT_TAG << " ";

    stream << TEXT_DATA_ATTR << "=\"" << xml_escape_double_quotes_attribute_value(tc.text) << "\" ";
    // font item
    const EmbossStyle &style = tc.style;
    stream << STYLE_NAME_ATTR <<  "=\"" << xml_escape_double_quotes_attribute_value(style.name) << "\" ";
    stream << FONT_DESCRIPTOR_ATTR << "=\"" << xml_escape_double_quotes_attribute_value(style.path) << "\" ";
    constexpr std::string_view dafault_type{"undefined"};
    std::string_view style_type = bimap_cvt(type_to_name, style.type, dafault_type);
    stream << FONT_DESCRIPTOR_TYPE_ATTR << "=\"" << style_type << "\" ";

    // font property
    const FontProp &fp = tc.style.prop;
    if (fp.char_gap.has_value())
        stream << CHAR_GAP_ATTR << "=\"" << *fp.char_gap << "\" ";
    if (fp.line_gap.has_value())
        stream << LINE_GAP_ATTR << "=\"" << *fp.line_gap << "\" ";

    stream << LINE_HEIGHT_ATTR << "=\"" << fp.size_in_mm << "\" ";
    if (fp.boldness.has_value())
        stream << BOLDNESS_ATTR << "=\"" << *fp.boldness << "\" ";
    if (fp.skew.has_value())
        stream << SKEW_ATTR << "=\"" << *fp.skew << "\" ";
    if (fp.per_glyph)
        stream << PER_GLYPH_ATTR << "=\"" << 1 << "\" ";
    stream << HORIZONTAL_ALIGN_ATTR << "=\"" << bimap_cvt(horizontal_align_to_name, fp.align.first, dafault_type) << "\" ";
    stream << VERTICAL_ALIGN_ATTR   << "=\"" << bimap_cvt(vertical_align_to_name,  fp.align.second, dafault_type) << "\" ";
    if (fp.collection_number.has_value())
        stream << COLLECTION_NUMBER_ATTR << "=\"" << *fp.collection_number << "\" ";
    // font descriptor
    if (fp.family.has_value())
        stream << FONT_FAMILY_ATTR << "=\"" << *fp.family << "\" ";
    if (fp.face_name.has_value())
        stream << FONT_FACE_NAME_ATTR << "=\"" << *fp.face_name << "\" ";
    if (fp.style.has_value())
        stream << FONT_STYLE_ATTR << "=\"" << *fp.style << "\" ";
    if (fp.weight.has_value())
        stream << FONT_WEIGHT_ATTR << "=\"" << *fp.weight << "\" ";

    stream << "/>\n"; // end TEXT_TAG
}
namespace {

FontProp::HorizontalAlign read_horizontal_align(const char **attributes, unsigned int num_attributes, const TextConfigurationSerialization::HorizontalAlignToName& horizontal_align_to_name){
    std::string horizontal_align_str = bbs_get_attribute_value_string(attributes, num_attributes, HORIZONTAL_ALIGN_ATTR);

    // Back compatibility
    // PS 2.6.0 do not have align
    if (horizontal_align_str.empty())
        return FontProp::HorizontalAlign::center;

    // Back compatibility
    // PS 2.6.1 store indices(0|1|2) instead of text for align
    if (horizontal_align_str.length() == 1) {
        int horizontal_align_int = 0;
        if(boost::spirit::qi::parse(horizontal_align_str.c_str(), horizontal_align_str.c_str() + 1, boost::spirit::qi::int_, horizontal_align_int))
            return static_cast<FontProp::HorizontalAlign>(horizontal_align_int);
    }

    return bimap_cvt(horizontal_align_to_name, std::string_view(horizontal_align_str), FontProp::HorizontalAlign::center);    
}


FontProp::VerticalAlign read_vertical_align(const char **attributes, unsigned int num_attributes, const TextConfigurationSerialization::VerticalAlignToName& vertical_align_to_name){
    std::string vertical_align_str = bbs_get_attribute_value_string(attributes, num_attributes, VERTICAL_ALIGN_ATTR);

    // Back compatibility
    // PS 2.6.0 do not have align
    if (vertical_align_str.empty())
        return FontProp::VerticalAlign::center;

    // Back compatibility
    // PS 2.6.1 store indices(0|1|2) instead of text for align
    if (vertical_align_str.length() == 1) {
        int vertical_align_int = 0;
        if(boost::spirit::qi::parse(vertical_align_str.c_str(), vertical_align_str.c_str() + 1, boost::spirit::qi::int_, vertical_align_int))
            return static_cast<FontProp::VerticalAlign>(vertical_align_int);
    }

    return bimap_cvt(vertical_align_to_name, std::string_view(vertical_align_str), FontProp::VerticalAlign::center);
}

} // namespace

std::optional<TextConfiguration> TextConfigurationSerialization::read(const char **attributes, unsigned int num_attributes)
{
    FontProp fp;
    int char_gap = bbs_get_attribute_value_int(attributes, num_attributes, CHAR_GAP_ATTR);
    if (char_gap != 0) fp.char_gap = char_gap;
    int line_gap = bbs_get_attribute_value_int(attributes, num_attributes, LINE_GAP_ATTR); 
    if (line_gap != 0) fp.line_gap = line_gap;
    float boldness = bbs_get_attribute_value_float(attributes, num_attributes, BOLDNESS_ATTR);
    if (std::fabs(boldness) > std::numeric_limits<float>::epsilon())
        fp.boldness = boldness;
    float skew = bbs_get_attribute_value_float(attributes, num_attributes, SKEW_ATTR);
    if (std::fabs(skew) > std::numeric_limits<float>::epsilon())
        fp.skew = skew;
    int per_glyph = bbs_get_attribute_value_int(attributes, num_attributes, PER_GLYPH_ATTR);
    if (per_glyph == 1) fp.per_glyph = true;

    fp.align = FontProp::Align(
        read_horizontal_align(attributes, num_attributes, horizontal_align_to_name),
        read_vertical_align(attributes, num_attributes, vertical_align_to_name));

    int collection_number = bbs_get_attribute_value_int(attributes, num_attributes, COLLECTION_NUMBER_ATTR);
    if (collection_number > 0) fp.collection_number = static_cast<unsigned int>(collection_number);

    fp.size_in_mm = bbs_get_attribute_value_float(attributes, num_attributes, LINE_HEIGHT_ATTR);

    std::string family = bbs_get_attribute_value_string(attributes, num_attributes, FONT_FAMILY_ATTR);
    if (!family.empty()) fp.family = family;
    std::string face_name = bbs_get_attribute_value_string(attributes, num_attributes, FONT_FACE_NAME_ATTR);
    if (!face_name.empty()) fp.face_name = face_name;
    std::string style = bbs_get_attribute_value_string(attributes, num_attributes, FONT_STYLE_ATTR);
    if (!style.empty()) fp.style = style;
    std::string weight = bbs_get_attribute_value_string(attributes, num_attributes, FONT_WEIGHT_ATTR);
    if (!weight.empty()) fp.weight = weight;

    std::string style_name = bbs_get_attribute_value_string(attributes, num_attributes, STYLE_NAME_ATTR);
    std::string font_descriptor = bbs_get_attribute_value_string(attributes, num_attributes, FONT_DESCRIPTOR_ATTR);
    std::string type_str = bbs_get_attribute_value_string(attributes, num_attributes, FONT_DESCRIPTOR_TYPE_ATTR);
    EmbossStyle::Type type = bimap_cvt(type_to_name, std::string_view{type_str}, EmbossStyle::Type::undefined);

    std::string text = bbs_get_attribute_value_string(attributes, num_attributes, TEXT_DATA_ATTR);
    EmbossStyle es{style_name, std::move(font_descriptor), type, std::move(fp)};
    return TextConfiguration{std::move(es), std::move(text)};
}

EmbossShape TextConfigurationSerialization::read_old(const char **attributes, unsigned int num_attributes)
{
    EmbossShape es;
    std::string fix_tr_mat_str = bbs_get_attribute_value_string(attributes, num_attributes, TRANSFORM_ATTR);
    if (!fix_tr_mat_str.empty())
        es.fix_3mf_tr = bbs_get_transform_from_3mf_specs_string(fix_tr_mat_str);


    if (bbs_get_attribute_value_int(attributes, num_attributes, USE_SURFACE_ATTR) == 1)
        es.projection.use_surface = true;

    es.projection.depth = bbs_get_attribute_value_float(attributes, num_attributes, DEPTH_ATTR);

    int use_surface = bbs_get_attribute_value_int(attributes, num_attributes, USE_SURFACE_ATTR);
    if (use_surface == 1)
        es.projection.use_surface = true;

    return es;
}

namespace {
Transform3d create_fix(const std::optional<Transform3d> &prev, const ModelVolume &volume)
{
    // IMPROVE: check if volume was modified (translated, rotated OR scaled)
    // when no change do not calculate transformation only store original fix matrix

    // Create transformation used after load actual stored volume
    // Orca: do not bake volume transformation into meshes
    // const Transform3d &actual_trmat = volume.get_matrix();
    const Transform3d& actual_trmat = Transform3d::Identity();

    const auto &vertices = volume.mesh().its.vertices;
    Vec3d       min      = actual_trmat * vertices.front().cast<double>();
    Vec3d       max      = min;
    for (const Vec3f &v : vertices) {
        Vec3d vd = actual_trmat * v.cast<double>();
        for (size_t i = 0; i < 3; ++i) {
            if (min[i] > vd[i])
                min[i] = vd[i];
            if (max[i] < vd[i])
                max[i] = vd[i];
        }
    }
    Vec3d       center     = (max + min) / 2;
    Transform3d post_trmat = Transform3d::Identity();
    post_trmat.translate(center);

    Transform3d fix_trmat = actual_trmat.inverse() * post_trmat;
    if (!prev.has_value())
        return fix_trmat;

    // check whether fix somehow differ previous
    if (fix_trmat.isApprox(Transform3d::Identity(), 1e-5))
        return *prev;

    return *prev * fix_trmat;
}

bool to_xml(std::stringstream &stream, const EmbossShape::SvgFile &svg, const ModelVolume &volume, mz_zip_archive &archive){
    if (svg.path_in_3mf.empty())
        return true; // EmbossedText OR unwanted store .svg file into .3mf (protection of copyRight)

    if (!svg.path.empty())
        stream << SVG_FILE_PATH_ATTR << "=\"" << xml_escape_double_quotes_attribute_value(svg.path) << "\" ";
    stream << SVG_FILE_PATH_IN_3MF_ATTR << "=\"" << xml_escape_double_quotes_attribute_value(svg.path_in_3mf) << "\" ";

    std::shared_ptr<std::string> file_data = svg.file_data;
    assert(file_data != nullptr); 
    if (file_data == nullptr && !svg.path.empty())
        file_data = read_from_disk(svg.path);
    if (file_data == nullptr) {
        BOOST_LOG_TRIVIAL(warning) << "Can't write svg file no filedata";
        return false;
    }
    const std::string &file_data_str = *file_data; 

    return mz_zip_writer_add_mem(&archive, svg.path_in_3mf.c_str(), 
        (const void *) file_data_str.c_str(), file_data_str.size(), MZ_DEFAULT_COMPRESSION);
}

} // namespace

void to_xml(std::stringstream &stream, const EmbossShape &es, const ModelVolume &volume, mz_zip_archive &archive)
{
    stream << "   <" << SHAPE_TAG << " ";
    if (es.svg_file.has_value())
        if(!to_xml(stream, *es.svg_file, volume, archive))
            BOOST_LOG_TRIVIAL(warning) << "Can't write svg file defiden embossed shape into 3mf";
    
    stream << SHAPE_SCALE_ATTR << "=\"" << es.scale << "\" ";

    if (!es.final_shape.is_healed)
        stream << UNHEALED_ATTR << "=\"" << 1 << "\" ";

    // projection
    const EmbossProjection &p = es.projection;
    stream << DEPTH_ATTR << "=\"" << p.depth << "\" ";
    if (p.use_surface)
        stream << USE_SURFACE_ATTR << "=\"" << 1 << "\" ";
    
    // FIX of baked transformation
    Transform3d fix = create_fix(es.fix_3mf_tr, volume);
    stream << TRANSFORM_ATTR << "=\"";
    _BBS_3MF_Exporter::add_transformation(stream, fix);
    stream << "\" ";

    stream << "/>\n"; // end SHAPE_TAG    
}

std::optional<EmbossShape> read_emboss_shape(const char **attributes, unsigned int num_attributes) {    
    double scale = bbs_get_attribute_value_float(attributes, num_attributes, SHAPE_SCALE_ATTR);
    int unhealed = bbs_get_attribute_value_int(attributes, num_attributes, UNHEALED_ATTR);
    bool is_healed = unhealed != 1;

    EmbossProjection projection;
    projection.depth = bbs_get_attribute_value_float(attributes, num_attributes, DEPTH_ATTR);
    if (is_approx(projection.depth, 0.))
        projection.depth = 10.;

    int use_surface  = bbs_get_attribute_value_int(attributes, num_attributes, USE_SURFACE_ATTR);
    if (use_surface == 1)
        projection.use_surface = true;     

    std::optional<Transform3d> fix_tr_mat;
    std::string fix_tr_mat_str = bbs_get_attribute_value_string(attributes, num_attributes, TRANSFORM_ATTR);
    if (!fix_tr_mat_str.empty()) { 
        fix_tr_mat = bbs_get_transform_from_3mf_specs_string(fix_tr_mat_str);
    }

    std::string file_path = bbs_get_attribute_value_string(attributes, num_attributes, SVG_FILE_PATH_ATTR);
    std::string file_path_3mf = bbs_get_attribute_value_string(attributes, num_attributes, SVG_FILE_PATH_IN_3MF_ATTR);

    // MayBe: store also shapes to not store svg
    // But be carefull curve will be lost -> scale will not change sampling
    // shapes could be loaded from SVG
    ExPolygonsWithIds shapes; 
    // final shape could be calculated from shapes
    HealedExPolygons final_shape;
    final_shape.is_healed = is_healed;

    EmbossShape::SvgFile svg{file_path, file_path_3mf};
    return EmbossShape{std::move(shapes), std::move(final_shape), scale, std::move(projection), std::move(fix_tr_mat), std::move(svg)};
}


} // namespace Slic3r
