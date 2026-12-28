#include "DualWall3mf.hpp"
#include "DualWallFilamentFallback.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/miniz_extension.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <expat.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <charconv>
#include <exception>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>

namespace Slic3r {
namespace {
using Json = nlohmann::json;
constexpr const char* extension_path = "Metadata/creality_dual_wall.json";
constexpr size_t max_extension_size = 512u * 1024u * 1024u;

struct Zip {
    mz_zip_archive value {};
    bool writing;
    bool opened = false;
    Zip(const std::string& path, bool write) : writing(write) {
        opened = write ? open_zip_writer(&value, path) : open_zip_reader(&value, path);
        if (!opened) throw std::runtime_error("Cannot open dual-wall project archive: " + path);
    }
    void close() {
        if (opened) {
            if (writing) close_zip_writer(&value); else close_zip_reader(&value);
            opened = false;
        }
    }
    ~Zip() { close(); }
};

struct TemporaryFile {
    std::string path;
    ~TemporaryFile() { boost::system::error_code ec; boost::filesystem::remove(path, ec); }
};

std::string read_entry(Zip& zip, mz_uint index) {
    mz_zip_archive_file_stat stat;
    if (!mz_zip_reader_file_stat(&zip.value, index, &stat) || stat.m_uncomp_size > std::string().max_size())
        throw std::runtime_error("Invalid dual-wall archive entry");
    std::string text(size_t(stat.m_uncomp_size), '\0');
    if (!mz_zip_reader_extract_to_mem(&zip.value, index, text.data(), text.size(), 0))
        throw std::runtime_error("Cannot read dual-wall archive entry");
    return text;
}

void add_entry(Zip& zip, const std::string& name, const std::string& text) {
    if (!mz_zip_writer_add_mem(&zip.value, name.c_str(), text.data(), text.size(), MZ_DEFAULT_COMPRESSION))
        throw std::runtime_error("Cannot write dual-wall archive entry: " + name);
}

void finish(Zip& zip) {
    if (!mz_zip_writer_finalize_archive(&zip.value))
        throw std::runtime_error("Cannot finalize dual-wall archive");
    zip.close();
}

unsigned long crc(const std::string& text) {
    return mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(text.data()), text.size());
}

bool suffix(const std::string& text, const char* ending) {
    const size_t size = std::char_traits<char>::length(ending);
    return text.size() >= size && text.compare(text.size() - size, size, ending) == 0;
}

bool transformable_entry(const std::string& name) {
    return (name.compare(0, 3, "3D/") == 0 && suffix(name, ".model")) ||
           name == "[Content_Types].xml" || name == "Metadata/model_settings.config" || name == "Metadata/layer_config_ranges.xml" ||
           name == "Metadata/custom_gcode_per_layer.xml" || name == "Metadata/project_settings.config" ||
           (name.compare(0, 26, "Metadata/process_settings_") == 0 && suffix(name, ".config"));
}

bool filament_key(const std::string& key) {
    static const std::set<std::string> keys { "extruder", "support_filament", "support_interface_filament",
        "wall_filament", "sparse_infill_filament", "solid_infill_filament", "wipe_tower_filament" };
    return keys.count(key) != 0;
}

bool sequence_key(const std::string& key) {
    return key == "first_layer_print_sequence" || key == "other_layers_print_sequence" ||
           key == "other_layers_print_sequence_nums";
}

int remap_id(int id, const std::vector<unsigned int>& map) {
    if (id <= 0) return id; // Zero inherits; negative custom G-code sentinels are not tools.
    return size_t(id) <= map.size() ? int(map[id - 1]) : 0;
}

std::vector<int> numbers(std::string text) {
    std::vector<int> result;
    size_t pos = 0;
    while (pos < text.size()) {
        if (text[pos] == ' ' || text[pos] == ',' || text[pos] == '\r' || text[pos] == '\n' || text[pos] == '\t') { ++pos; continue; }
        int value;
        const auto parsed = std::from_chars(text.data() + pos, text.data() + text.size(), value);
        if (parsed.ec != std::errc()) throw std::runtime_error("Invalid filament reference in project");
        result.push_back(value);
        pos = size_t(parsed.ptr - text.data());
    }
    return result;
}

std::string join(const std::vector<int>& values, const char* separator) {
    std::string result;
    for (int value : values) { if (!result.empty()) result += separator; result += std::to_string(value); }
    return result;
}

void map_unique(std::vector<int>& values, const std::vector<unsigned int>& map) {
    std::vector<int> result;
    for (int value : values) {
        value = remap_id(value, map);
        if (std::find(result.begin(), result.end(), value) == result.end()) result.push_back(value);
    }
    values = std::move(result);
}

// Other-layer sequences are fixed-width rows: start layer, end layer, tool IDs.
// Layer numbers must not be remapped as if they were filament IDs.
void map_other_sequence(std::vector<int>& values, int& count, const std::vector<unsigned int>& map) {
    if (count <= 0 || values.empty()) return;
    if (values.size() % size_t(count) != 0 || values.size() / size_t(count) < 3)
        throw std::runtime_error("Invalid other-layer filament sequence");
    const size_t width = values.size() / size_t(count);
    size_t mapped_width = 0;
    std::vector<int> result;
    for (size_t offset = 0; offset < values.size(); offset += width) {
        std::vector<int> tools(values.begin() + offset + 2, values.begin() + offset + width);
        map_unique(tools, map);
        if (offset != 0 && tools.size() != mapped_width) { values.clear(); count = 0; return; }
        mapped_width = tools.size();
        result.insert(result.end(), {values[offset], values[offset + 1]});
        result.insert(result.end(), tools.begin(), tools.end());
    }
    values = std::move(result);
}

struct Edit { size_t offset, length; std::string replacement; };

// Record offsets in the *fallback* bytes. Geometry is stored once, while each
// changed paint/config value has an exact, reversible patch in the extension.
Json apply_edits(std::string& text, std::vector<Edit> edits) {
    const auto original_crc = crc(text);
    const auto original_size = text.size();
    std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.offset < b.offset; });
    Json patches = Json::array();
    std::string output;
    size_t previous = 0;
    for (const Edit& edit : edits) {
        if (edit.offset < previous || edit.offset > text.size() || edit.length > text.size() - edit.offset)
            throw std::runtime_error("Overlapping dual-wall archive patches");
        output.append(text, previous, edit.offset - previous);
        const std::string original = text.substr(edit.offset, edit.length);
        if (original != edit.replacement)
            patches.push_back({output.size(), edit.replacement.size(), original});
        output += edit.replacement;
        previous = edit.offset + edit.length;
    }
    if (patches.empty()) return Json();
    output.append(text, previous, text.size() - previous);
    text = std::move(output);
    return Json{{"original_crc", original_crc}, {"original_size", original_size}, {"patches", std::move(patches)}};
}

std::vector<int> json_numbers(const Json& value) {
    if (value.is_array()) {
        std::vector<int> result;
        for (const auto& item : value) {
            auto one = json_numbers(item);
            result.insert(result.end(), one.begin(), one.end());
        }
        return result;
    }
    return numbers(value.is_string() ? value.get<std::string>() : value.dump());
}

Json json_values(const Json& old, const std::vector<int>& values) {
    if (old.is_array()) {
        Json result = Json::array();
        for (int value : values) {
            if (old.empty() || old.front().is_string()) result.push_back(std::to_string(value));
            else result.push_back(value);
        }
        return result;
    }
    if (old.is_string()) return join(values, ",");
    return values.empty() ? Json(0) : Json(values.front());
}

Json transform_json(std::string& text, const DualWallFilamentFallback& plan) {
    Json config = Json::parse(text);
    const Json original = config;
    for (auto it = config.begin(); it != config.end(); ++it) {
        if (filament_key(it.key())) {
            auto values = json_numbers(it.value());
            for (int& value : values) value = remap_id(value, plan.id_remap);
            it.value() = json_values(it.value(), values);
        }
    }
    if (config.contains("mixed_filament_definitions")) config["mixed_filament_definitions"] = plan.definitions;
    if (config.contains("first_layer_print_sequence")) {
        auto values = json_numbers(config["first_layer_print_sequence"]);
        map_unique(values, plan.id_remap);
        config["first_layer_print_sequence"] = json_values(config["first_layer_print_sequence"], values);
    }
    if (config.contains("other_layers_print_sequence") && config.contains("other_layers_print_sequence_nums")) {
        auto values = json_numbers(config["other_layers_print_sequence"]);
        auto counts = json_numbers(config["other_layers_print_sequence_nums"]);
        if (counts.size() != 1) throw std::runtime_error("Invalid other-layer sequence count");
        int count = counts.front();
        map_other_sequence(values, count, plan.id_remap);
        config["other_layers_print_sequence"] = json_values(config["other_layers_print_sequence"], values);
        config["other_layers_print_sequence_nums"] = json_values(config["other_layers_print_sequence_nums"], {count});
    }
    if (config == original) return Json();
    return apply_edits(text, {{0, text.size(), config.dump(4)}});
}

struct XmlRecord { std::string key, value; size_t offset, length, scope; };
struct XmlTransformer {
    const std::string& text;
    const DualWallFilamentFallback& plan;
    XML_Parser parser;
    std::exception_ptr failure;
    std::vector<Edit> edits;
    std::vector<XmlRecord> records;
    std::vector<size_t> scopes;
    size_t next_scope = 0;
    std::vector<std::pair<size_t, size_t>> options;

    XmlTransformer(const std::string& data, const DualWallFilamentFallback& fallback)
        : text(data), plan(fallback), parser(XML_ParserCreate(nullptr)) {
        if (!parser) throw std::bad_alloc();
    }
    ~XmlTransformer() { XML_ParserFree(parser); }

    // Expat supplies decoded values; locate the corresponding raw byte span so
    // entity escaping, whitespace and all unrelated XML remain unchanged.
    std::pair<size_t, size_t> attribute(const std::string& key) const {
        size_t pos = size_t(XML_GetCurrentByteIndex(parser)) + 1;
        auto whitespace = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
        while (pos < text.size() && !whitespace(text[pos]) && text[pos] != '>' && text[pos] != '/') ++pos;
        while (pos < text.size()) {
            while (pos < text.size() && whitespace(text[pos])) ++pos;
            if (pos == text.size() || text[pos] == '/' || text[pos] == '>') break;
            const size_t start = pos;
            while (pos < text.size() && !whitespace(text[pos]) && text[pos] != '=') ++pos;
            const std::string name = text.substr(start, pos - start);
            while (pos < text.size() && whitespace(text[pos])) ++pos;
            if (pos == text.size() || text[pos++] != '=') break;
            while (pos < text.size() && whitespace(text[pos])) ++pos;
            if (pos == text.size() || (text[pos] != '\'' && text[pos] != '"')) break;
            const char quote = text[pos++];
            const size_t begin = pos;
            pos = text.find(quote, pos);
            if (pos == std::string::npos) break;
            if (name == key) return {begin, pos - begin};
            ++pos;
        }
        throw std::runtime_error("Cannot locate dual-wall XML attribute");
    }

    void start(const char* name, const char** attrs) {
        const size_t parent = scopes.empty() ? 0 : scopes.back();
        scopes.push_back(++next_scope);
        std::map<std::string, std::string> values;
        // Most mesh tags contain no material data. Avoid allocating maps for vertices.
        const std::string_view tag(name);
        if (tag != "triangle" && tag != "metadata" && tag != "option" && tag != "layer") return;
        if (tag == "triangle") {
            for (size_t i = 0; attrs[i]; i += 2) {
                if (std::string_view(attrs[i]) != "paint_color") continue;
                const std::string original(attrs[i + 1]);
                auto mapped = remap_dual_wall_paint(original, plan.id_remap);
                if (mapped != original) {
                    auto span = attribute("paint_color");
                    edits.push_back({span.first, span.second, std::move(mapped)});
                }
                break;
            }
            return;
        }
        for (size_t i = 0; attrs[i]; i += 2) values.emplace(attrs[i], attrs[i + 1]);
        if (tag == "metadata" && values.count("key") && values.count("value")) {
            const auto& key = values.at("key");
            if (filament_key(key) || sequence_key(key)) {
                auto span = attribute("value");
                records.push_back({key, values.at("value"), span.first, span.second, parent});
            }
        } else if (tag == "option" && values.count("opt_key") && filament_key(values.at("opt_key"))) {
            const size_t offset = size_t(XML_GetCurrentByteIndex(parser)) + size_t(XML_GetCurrentByteCount(parser));
            records.push_back({values.at("opt_key"), {}, offset, 0, parent});
            options.emplace_back(scopes.size(), records.size() - 1);
        } else if (tag == "layer" && values.count("extruder")) {
            auto span = attribute("extruder");
            records.push_back({"extruder", values.at("extruder"), span.first, span.second, parent});
        }
    }

    void end() {
        if (!options.empty() && options.back().first == scopes.size()) {
            auto& record = records[options.back().second];
            record.length = size_t(XML_GetCurrentByteIndex(parser)) - record.offset;
            record.value = text.substr(record.offset, record.length);
            options.pop_back();
        }
        scopes.pop_back();
    }

    void parse() {
        XML_SetUserData(parser, this);
        XML_SetElementHandler(parser, [](void* user, const char* name, const char** attrs) {
            auto& self = *static_cast<XmlTransformer*>(user);
            try { self.start(name, attrs); } catch (...) { self.failure = std::current_exception(); XML_StopParser(self.parser, XML_FALSE); }
        }, [](void* user, const char*) {
            auto& self = *static_cast<XmlTransformer*>(user);
            try { self.end(); } catch (...) { self.failure = std::current_exception(); XML_StopParser(self.parser, XML_FALSE); }
        });
        for (size_t offset = 0; offset < text.size();) {
            const size_t count = std::min<size_t>(1024 * 1024, text.size() - offset);
            const bool success = XML_Parse(parser, text.data() + offset, int(count), offset + count == text.size()) != XML_STATUS_ERROR;
            if (failure) std::rethrow_exception(failure);
            if (!success) throw std::runtime_error("Invalid XML while saving dual-wall compatibility data");
            offset += count;
        }
        for (auto& record : records) {
            auto values = numbers(record.value);
            if (filament_key(record.key)) {
                for (int& value : values) value = remap_id(value, plan.id_remap);
            } else if (record.key == "first_layer_print_sequence") {
                map_unique(values, plan.id_remap);
            } else if (record.key == "other_layers_print_sequence") {
                auto count_record = std::find_if(records.begin(), records.end(), [&](const XmlRecord& other) {
                    return other.scope == record.scope && other.key == "other_layers_print_sequence_nums";
                });
                if (count_record == records.end()) continue;
                auto counts = numbers(count_record->value);
                if (counts.size() != 1) throw std::runtime_error("Invalid other-layer sequence count");
                int count = counts.front();
                map_other_sequence(values, count, plan.id_remap);
                if (count != counts.front()) edits.push_back({count_record->offset, count_record->length, std::to_string(count)});
            } else continue;
            const auto replacement = join(values, " ");
            if (replacement != record.value) edits.push_back({record.offset, record.length, replacement});
        }
    }
};

DualWallFilamentFallback plan_from_config(const DynamicPrintConfig& config) {
    const auto* definitions = config.option<ConfigOptionString>("mixed_filament_definitions");
    if (!definitions || definitions->value.empty()) return {};
    std::vector<std::string> colors;
    for (const auto* key : {"filament_colour", "filament_settings_id", "filament_ids", "default_filament_colour"}) {
        const auto* option = config.option<ConfigOptionStrings>(key);
        if (option && !option->values.empty()) {
            colors = option->values;
            if (std::string(key) != "filament_colour" && std::string(key) != "default_filament_colour")
                std::fill(colors.begin(), colors.end(), "#FFFFFF");
            break;
        }
    }
    if (colors.empty()) {
        const auto* nozzles = config.option<ConfigOptionFloats>("nozzle_diameter");
        if (nozzles) colors.assign(nozzles->values.size(), "#FFFFFF");
    }
    if (colors.empty()) throw std::runtime_error("Missing physical filaments for dual-wall compatibility");
    MixedFilamentManager manager;
    manager.load_custom_entries(definitions->value, colors);
    return make_dual_wall_filament_fallback(manager, colors.size());
}

std::map<std::string, mz_zip_archive_file_stat> inventory(Zip& zip) {
    std::map<std::string, mz_zip_archive_file_stat> result;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip.value); ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip.value, i, &stat) || !result.emplace(stat.m_filename, stat).second)
            throw std::runtime_error("Invalid or duplicate dual-wall archive entry");
    }
    return result;
}
} // namespace

DualWall3mfRestore::~DualWall3mfRestore() {
    boost::system::error_code ec;
    boost::filesystem::remove(path, ec);
}

bool make_dual_wall_3mf_compatible(const std::string& archive_path, const DynamicPrintConfig& config, std::string& error) {
    try {
        const auto plan = plan_from_config(config);
        if (!plan.needed) return true;
        TemporaryFile temporary {boost::filesystem::unique_path(archive_path + ".compat-%%%%-%%%%").string()};
        Zip source(archive_path, false);
        Zip output(temporary.path, true);
        Json extension {{"schema", "creality.dual_wall"}, {"version", 1},
                        {"fallback", "outer_wall"}, {"inventory", Json::object()}, {"entries", Json::object()}};
        bool project_config = false;
        for (const auto& item : inventory(source)) {
            const auto& name = item.first;
            const auto& stat = item.second;
            if (name == extension_path) continue;
            unsigned long checksum = stat.m_crc32;
            mz_uint64 size = stat.m_uncomp_size;
            bool patched = false;
            if (transformable_entry(name)) {
                std::string text = read_entry(source, stat.m_file_index);
                Json entry;
                if (name == "[Content_Types].xml") {
                    const size_t closing = text.rfind("</Types>");
                    if (closing == std::string::npos) throw std::runtime_error("Missing archive content types");
                    entry = apply_edits(text, {{closing, 0,
                        " <Override PartName=\"/Metadata/creality_dual_wall.json\" ContentType=\"application/json\"/>\n"}});
                } else if (name == "Metadata/project_settings.config" || name.compare(0, 26, "Metadata/process_settings_") == 0) {
                    entry = transform_json(text, plan);
                    project_config |= name == "Metadata/project_settings.config";
                } else {
                    XmlTransformer transformer(text, plan);
                    transformer.parse();
                    entry = apply_edits(text, std::move(transformer.edits));
                }
                patched = !entry.is_null();
                if (patched) extension["entries"][name] = std::move(entry);
                if (patched) {
                    checksum = crc(text);
                    size = text.size();
                    add_entry(output, name, text);
                } else if (!mz_zip_writer_add_from_zip_reader(&output.value, &source.value, stat.m_file_index)) {
                    throw std::runtime_error("Cannot copy unchanged dual-wall archive entry");
                }
            } else if (!mz_zip_writer_add_from_zip_reader(&output.value, &source.value, stat.m_file_index)) {
                throw std::runtime_error("Cannot copy dual-wall archive entry");
            }
            extension["inventory"][name] = {{"crc", checksum}, {"size", size}, {"patched", patched}};
        }
        if (!project_config || !extension["entries"].contains("Metadata/project_settings.config"))
            throw std::runtime_error("Missing dual-wall project settings in archive");
        const std::string manifest = extension.dump();
        if (manifest.size() > max_extension_size) throw std::runtime_error("Dual-wall compatibility extension is too large");
        add_entry(output, extension_path, manifest);
        finish(output);
        source.close();
        // The caller still owns its original destination until its final rename.
        boost::filesystem::remove(archive_path);
        boost::filesystem::rename(temporary.path, archive_path);
        return true;
    } catch (const std::exception& exception) {
        error = std::string("Failed to save dual-wall compatibility data: ") + exception.what();
        return false;
    }
}

std::unique_ptr<DualWall3mfRestore> restore_dual_wall_3mf(const std::string& archive_path) {
    try {
        Zip source(archive_path, false);
        auto files = inventory(source);
        const auto manifest = files.find(extension_path);
        if (manifest == files.end()) return nullptr;
        if (manifest->second.m_uncomp_size > max_extension_size) throw std::runtime_error("Oversized extension");
        const Json extension = Json::parse(read_entry(source, manifest->second.m_file_index));
        if (extension.at("schema") != "creality.dual_wall" || extension.at("version") != 1 || extension.at("fallback") != "outer_wall")
            throw std::runtime_error("Unsupported extension version");
        const auto& expected = extension.at("inventory");
        const auto& entries = extension.at("entries");
        if (!expected.is_object() || !entries.is_object() || expected.size() + 1 != files.size() ||
            !entries.contains("Metadata/project_settings.config")) throw std::runtime_error("Incomplete extension");
        // Check the entire archive binding before restoring any state. Even a
        // geometry edit in an entry with no paint patches invalidates the snapshot.
        for (auto it = expected.begin(); it != expected.end(); ++it) {
            const auto found = files.find(it.key());
            if (found == files.end() || it.value().at("patched").get<bool>() != entries.contains(it.key()) ||
                it.value().at("crc").get<mz_uint64>() != found->second.m_crc32 ||
                it.value().at("size").get<mz_uint64>() != found->second.m_uncomp_size)
                throw std::runtime_error("Standard project data changed since dual-wall save");
        }
        for (auto it = entries.begin(); it != entries.end(); ++it)
            if (!transformable_entry(it.key()) || !expected.contains(it.key())) throw std::runtime_error("Invalid extension target");
        auto result = std::make_unique<DualWall3mfRestore>();
        result->path = (boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("creality-dual-wall-%%%%-%%%%-%%%%.3mf")).string();
        Zip output(result->path, true);
        for (const auto& file : files) {
            if (file.first == extension_path) continue;
            const auto patch_entry = entries.find(file.first);
            if (patch_entry == entries.end()) {
                if (!mz_zip_writer_add_from_zip_reader(&output.value, &source.value, file.second.m_file_index))
                    throw std::runtime_error("Cannot restore archive entry");
                continue;
            }
            const auto& entry = patch_entry.value();
            const auto& patches = entry.at("patches");
            if (!patches.is_array() || patches.empty()) throw std::runtime_error("Invalid extension patches");
            const std::string fallback = read_entry(source, file.second.m_file_index);
            std::string original;
            size_t previous = 0;
            for (const auto& patch : patches) {
                if (!patch.is_array() || patch.size() != 3 || !patch[0].is_number_unsigned() ||
                    !patch[1].is_number_unsigned() || !patch[2].is_string()) throw std::runtime_error("Invalid extension patch");
                const auto offset = patch[0].get<size_t>();
                const auto length = patch[1].get<size_t>();
                if (offset < previous || offset > fallback.size() || length > fallback.size() - offset)
                    throw std::runtime_error("Extension patch is out of bounds");
                original.append(fallback, previous, offset - previous);
                original += patch[2].get_ref<const std::string&>();
                previous = offset + length;
            }
            original.append(fallback, previous, fallback.size() - previous);
            if (original.size() != entry.at("original_size").get<size_t>() || crc(original) != entry.at("original_crc").get<unsigned long>())
                throw std::runtime_error("Extension restoration checksum mismatch");
            add_entry(output, file.first, original);
        }
        finish(output);
        return result;
    } catch (const std::exception& exception) {
        BOOST_LOG_TRIVIAL(warning) << "Dual-wall 3MF extension was not restored; using standard project data: " << exception.what();
        return nullptr;
    }
}
} // namespace Slic3r
