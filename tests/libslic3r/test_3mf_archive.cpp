#include <catch2/catch.hpp>
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Format/ThreeMFArchive.hpp"

#ifdef _WIN32
#include <boost/filesystem/path.hpp>
#include <boost/nowide/utf8_codecvt.hpp>
#endif

#include <fstream>
#include <random>

namespace {
namespace archive = Slic3r::ThreeMFArchive;
namespace fs = std::filesystem;

std::string native_name(const char *name) { return name; }

struct TempFolder {
    fs::path root = fs::temp_directory_path() / ("cp-3mf-" + std::to_string(std::random_device{}()));
    TempFolder() { REQUIRE(fs::create_directory(root)); }
    ~TempFolder() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

struct MemoryZip {
    mz_zip_archive zip{};
    void *data = nullptr;
    std::string raw = "Auxiliaries/cover.png";

    std::string unicode(const std::string &name) const {
        std::string result = "up";
        const unsigned length = unsigned(name.size()) + 5;
        result += char(length);
        result += char(length >> 8);
        result += char(1);
        const auto crc = mz_crc32(0, reinterpret_cast<const unsigned char *>(raw.data()), raw.size());
        for (unsigned shift = 0; shift < 32; shift += 8)
            result += char(crc >> shift);
        return result + name;
    }

    void open(const std::string &local, const std::string &central, const char *next = nullptr, size_t length = 3) {
        size_t size = 0;
        REQUIRE(mz_zip_writer_init_heap(&zip, 0, 0));
        REQUIRE(mz_zip_writer_add_mem_ex_v2(&zip, raw.c_str(), "a\nb", raw.back() == '/' ? 0 : length, nullptr, 0,
            MZ_ZIP_FLAG_ASCII_FILENAME, 0, 0, nullptr, local.data(), mz_uint(local.size()),
            central.data(), mz_uint(central.size())));
        if (next)
            REQUIRE(mz_zip_writer_add_mem(&zip, next, "abc", 3, 0));
        REQUIRE(mz_zip_writer_finalize_heap_archive(&zip, &data, &size));
        REQUIRE(mz_zip_writer_end(&zip));
        REQUIRE(mz_zip_reader_init_mem(&zip, data, size, 0));
    }

    ~MemoryZip() {
        mz_zip_end(&zip);
        mz_free(data);
    }
};

TEST_CASE("3MF package paths are relative and unambiguous", "[3mf_archive]")
{
    for (auto name : {"", ".", "..", "/absolute", "\\root", "C:relative", "C:/absolute", "\\\\server\\file",
                      "dir/../file", "dir\\..\\file", "dir/..", "dir/./file", "dir//file", "dir/file:stream",
                      "dir/.. /file", "dir/file.", "dir/"}) {
        CAPTURE(name);
        CHECK_FALSE(archive::safe_path(name));
    }
    CHECK_FALSE(archive::safe_path(std::string("name\0.ext", 9)));
    CHECK(archive::safe_path("Auxiliaries/", true));
    CHECK(archive::safe_path("Auxiliaries/封面/画像..png"));
    CHECK(archive::safe_path("Metadata/plate_1.gcode"));
#ifdef _WIN32
    CHECK_FALSE(archive::safe_path("Metadata/NuL.png"));
    CHECK_FALSE(archive::safe_path("Metadata/COM1.txt"));
#endif
}

TEST_CASE("3MF ignores only a verified empty root directory marker", "[3mf_archive]")
{
    MemoryZip file;
    file.raw = "./";
    std::vector<std::string> paths;
    CHECK_FALSE(archive::safe_path("./", true));
    CHECK_FALSE(archive::safe_path("./cover.png"));
    CHECK_FALSE(archive::safe_path("dir/./", true));

    SECTION("The next file keeps its original ZIP index") {
        file.open({}, {}, "Auxiliaries/cover.png");
        REQUIRE(archive::validated_paths(file.zip, paths, native_name));
        REQUIRE(paths.size() == 2);
        CHECK(paths[0].empty());
        CHECK(paths[1] == "Auxiliaries/cover.png");
        TempFolder tmp;
        CHECK_FALSE(archive::extract(file.zip, 0, tmp.root.u8string(), paths[0]));
        REQUIRE(archive::extract(file.zip, 1, tmp.root.u8string(), paths[1]));
        CHECK(fs::file_size(tmp.root / paths[1]) == 3);
    }
    SECTION("The marker does not end validation of subsequent entries") {
        file.open({}, {}, "Auxiliaries//note.txt");
        CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
    }
    SECTION("A matching Unicode name is allowed") {
        const auto extra = file.unicode("./");
        file.open(extra, extra);
        CHECK(archive::validated_paths(file.zip, paths, native_name));
    }
    SECTION("A local alias cannot redirect the marker") {
        file.open(file.unicode("Auxiliaries/other.png"), {});
        CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
    }
    SECTION("A central alias cannot redirect the marker") {
        file.open({}, file.unicode("Auxiliaries/other.png"));
        CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
    }
}

// miniz's writer always stores directories and uses '/' only. Build one
// directory record to cover other ZIP writers without external test files.
struct DirectoryZip {
    std::string bytes;
    mz_zip_archive zip{};

    void put(unsigned value, int width) {
        for (int i = 0; i < width; ++i) {
            bytes += char(value);
            value >>= 8;
        }
    }

    DirectoryZip(const std::string &name, bool zip64, const std::string &compressed = {},
                 unsigned logical_size = 0, bool directory = true) {
        const unsigned method = compressed.empty() ? 0 : MZ_DEFLATED;
        auto header = [&](bool local) {
            put(zip64 ? 45 : 20, 2);
            put(0, 2);
            put(method, 2);
            put(0, 4); // time/date
            put(0, 4); // CRC of empty data
            put(zip64 && local ? 0xffffffffu : unsigned(compressed.size()), 4);
            put(zip64 && local ? 0xffffffffu : 0, 4);
            put(unsigned(name.size()), 2);
            put(zip64 && local ? 20 : 0, 2);
        };
        bytes += "PK\x03\x04";
        header(true);
        bytes += name;
        if (zip64) {
            put(1, 2);
            put(16, 2);
            put(logical_size, 8);
            put(unsigned(compressed.size()), 8);
        }
        bytes += compressed;
        const unsigned offset = unsigned(bytes.size());
        bytes += "PK\x01\x02";
        put(20, 2);
        header(false);
        put(0, 6); // comment length, disk and internal attributes
        put(directory ? 16 : 0, 4);
        put(0, 4);
        bytes += name;
        const unsigned size = unsigned(bytes.size()) - offset;
        bytes += "PK\x05\x06";
        put(0, 4);
        put(1, 2);
        put(1, 2);
        put(size, 4);
        put(offset, 4);
        put(0, 2);
        REQUIRE(mz_zip_reader_init_mem(&zip, bytes.data(), bytes.size(), 0));
    }
    ~DirectoryZip() { mz_zip_reader_end(&zip); }
};

TEST_CASE("3MF accepts equivalent empty directory encodings", "[3mf_archive]")
{
    const std::string deflated("\x03\x00", 2);
    std::vector<std::string> paths;
    for (auto name : {"./", ".\\", "Auxiliaries/Manual/"}) {
        for (bool zip64 : {false, true}) {
            for (const auto &data : {std::string(), deflated}) {
                CAPTURE(name, zip64, data.size());
                DirectoryZip file(name, zip64, data);
                REQUIRE(archive::validated_paths(file.zip, paths, native_name));
                REQUIRE(paths.size() == 1);
                CHECK(paths.front() == (name[0] == '.' ? "" : name));
            }
        }
    }
}

TEST_CASE("3MF rejects inconsistent root markers", "[3mf_archive]")
{
    const std::string deflated("\x03\x00", 2);
    std::vector<std::string> paths;
    SECTION("Non-empty ZIP64 local sizes are not placeholders") {
        DirectoryZip file("./", true, {}, 1);
        CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
    }
    SECTION("A backslash marker must really be a directory") {
        DirectoryZip file(".\\", false, {}, 0, false);
        CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
    }
    SECTION("A compressed marker must contain exactly one empty stream") {
        for (const auto &data : {deflated.substr(0, 1), deflated + "x", std::string("\x73\x04\x00", 3)}) {
            DirectoryZip file("./", false, data);
            CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
        }
    }
}

TEST_CASE("3MF resolves repacked parts without changing their ZIP indexes", "[3mf_archive]")
{
    std::vector<std::string> paths;
    for (const auto &item : std::vector<std::pair<std::string, std::string>>{
            {"./Auxiliaries/readme.txt", "Auxiliaries/readme.txt"},
            {"Auxiliaries/./readme.txt", "Auxiliaries/readme.txt"},
            {"Auxiliaries\\Manual\\readme.txt", "Auxiliaries/Manual/readme.txt"},
            {"./_rels/.rels", "_rels/.rels"},
            {"./3D/./3dmodel.model", "3D/3dmodel.model"},
            {"Auxiliaries/封面/模型 v2.txt", "Auxiliaries/封面/模型 v2.txt"},
            {"__MACOSX/Auxiliaries/._readme.txt", "__MACOSX/Auxiliaries/._readme.txt"},
            {"Auxiliaries/.preview/readme.txt", "Auxiliaries/.preview/readme.txt"},
            {"Auxiliaries/test..v2.txt", "Auxiliaries/test..v2.txt"},
            {"Auxiliaries/Cafe\u0301.txt", "Auxiliaries/Cafe\u0301.txt"}}) {
        CAPTURE(item.first);
        MemoryZip file;
        file.raw = item.first;
        file.open({}, {}, "Metadata/plate_1.png");
        REQUIRE(archive::validated_paths(file.zip, paths, native_name));
        REQUIRE(paths.size() == 2);
        CHECK(paths[0] == item.second);
        CHECK(archive::locate_part(file.zip, item.second) == 0);
        CHECK(archive::locate_part(file.zip, "./Metadata/plate_1.png") == 1);
        TempFolder tmp;
        REQUIRE(archive::extract(file.zip, 0, tmp.root.u8string(), paths[0]));
        CHECK(fs::file_size(tmp.root / fs::u8path(item.second)) == 3);
    }
}

TEST_CASE("3MF distinguishes empty files from ambiguous names", "[3mf_archive]")
{
    std::vector<std::string> paths;
    SECTION("Empty text attachments remain ordinary entries") {
        MemoryZip file;
        file.raw = "Auxiliaries/empty.txt";
        file.open({}, {}, nullptr, 0);
        REQUIRE(archive::validated_paths(file.zip, paths, native_name));
        CHECK(paths.at(0) == file.raw);
    }
    SECTION("Normalization cannot hide empty components, parents or duplicate names") {
        for (auto name : {"./Auxiliaries//cover.png", "Auxiliaries/./../cover.png", ".//cover.png",
                          "./Auxiliaries/cover.png", "Auxiliaries/./COVER.png"}) {
            MemoryZip file;
            file.raw = name;
            file.open({}, {}, "Auxiliaries/cover.png");
            CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
        }
        MemoryZip reverse;
        reverse.open({}, {}, "./Auxiliaries/cover.png");
        CHECK_FALSE(archive::validated_paths(reverse.zip, paths, native_name));
    }
    SECTION("Unicode names use the same normalization and collision checks") {
        MemoryZip file;
        const auto alias = file.unicode("Auxiliaries/./说明.txt");
        file.open(alias, alias, "Auxiliaries/说明.txt");
        CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
    }
}

TEST_CASE("3MF writes long attachment paths under the project directory", "[3mf_archive]")
{
    TempFolder tmp;
    MemoryZip file;
    file.raw = "Auxiliaries/";
    for (int i = 0; i < 12; ++i)
        file.raw += "ManualsAndDocumentation/";
    file.raw += "readme.txt";
    file.open({}, {});
    std::vector<std::string> paths;
    REQUIRE(archive::validated_paths(file.zip, paths, native_name));
    REQUIRE(archive::extract(file.zip, 0, tmp.root.u8string(), paths.at(0)));
#ifdef _WIN32
    // Use an extended path for verification and TempFolder cleanup as well.
    tmp.root = L"\\\\?\\" + tmp.root.native();
#endif
    const auto target = tmp.root / fs::u8path(paths.at(0)).make_preferred();
    CHECK(fs::file_size(target) == 3);
    fs::path staging = target;
    staging += ".part";
    CHECK_FALSE(fs::exists(staging));
}

TEST_CASE("3MF validates Unicode names and both ZIP headers", "[3mf_archive]")
{
    MemoryZip file;
    std::vector<std::string> paths;
    const std::string name = "Auxiliaries/封面/画像.png";
    const auto extra = file.unicode(name);
    SECTION("Long extra data and multi-byte names are preserved") {
        const std::string padding = std::string("\x34\x12\x00\x04", 4) + std::string(1024, 'x');
        file.open(extra, padding + extra);
        REQUIRE(archive::validated_paths(file.zip, paths, native_name));
        REQUIRE(paths.size() == 1);
        CHECK(paths.front() == name);
    }
    SECTION("Conflicting local and central aliases fail validation") {
        file.open(file.unicode("Auxiliaries/other.png"), extra);
        CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
    }
    SECTION("The local header is checked even without a central Unicode field") {
        file.open(extra.substr(0, extra.size() - 1), {});
        CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
    }
    SECTION("The central Unicode field is checked even without a local alias") {
        file.open({}, file.unicode("Auxiliaries/../cover.png"));
        CHECK_FALSE(archive::validated_paths(file.zip, paths, native_name));
    }
    SECTION("The native decoder cannot supply an unchecked name") {
        file.open({}, {});
        CHECK_FALSE(archive::validated_paths(file.zip, paths, [](const char *) {
            return std::string("../cover.png");
        }));
    }
    SECTION("Unsafe, duplicate, truncated or corrupt extra fields are rejected") {
        std::string parsed;
        CHECK_FALSE(archive::unicode_path(file.unicode("dir/../file"), file.raw, parsed));
        CHECK_FALSE(archive::unicode_path(extra + extra, file.raw, parsed));
        CHECK_FALSE(archive::unicode_path(extra.substr(0, extra.size() - 1), file.raw, parsed));
        CHECK_FALSE(archive::unicode_path(extra, "wrong-name", parsed));
    }
}

TEST_CASE("3MF extraction stays inside the project and preserves binary data", "[3mf_archive]")
{
    TempFolder tmp;
    MemoryZip file;
    file.open({}, {});
    const auto project = tmp.root / "project";
    REQUIRE(fs::create_directory(project));
    const std::string name = "Auxiliaries/封面/画像.png";
    const auto output = project / fs::u8path(name);
    const auto outside = tmp.root / "existing.txt";
    std::ofstream(outside) << "original";
    CHECK_FALSE(archive::extract(file.zip, 0, project.u8string(), "../existing.txt"));
    REQUIRE(archive::extract(file.zip, 0, project.u8string(), name));
    CHECK(fs::file_size(output) == 3);
    CHECK_FALSE(archive::extract(file.zip, 1, project.u8string(), name));
    CHECK_FALSE(fs::exists(project / fs::u8path(name + ".part")));
    CHECK(fs::file_size(output) == 3);
    fs::remove(output);
    fs::create_hard_link(outside, output);
    REQUIRE(archive::extract(file.zip, 0, project.u8string(), name));
    CHECK(fs::file_size(outside) == 8);
    CHECK_FALSE(fs::equivalent(outside, output));
    std::error_code ec;
    fs::create_directory_symlink(tmp.root, project / "linked", ec);
    if (!ec)
        CHECK_FALSE(archive::extract(file.zip, 0, project.u8string(), "linked/existing.txt"));
    CHECK(fs::file_size(outside) == 8);
}

TEST_CASE("3MF export preserves Unicode attachment names and binary content", "[3mf_archive]")
{
#ifdef _WIN32
    // Match the application's boost::nowide::nowide_filesystem() for this test only.
    struct PathLocale {
        std::locale previous = boost::filesystem::path::imbue(
            std::locale(std::locale(), new boost::nowide::utf8_codecvt<wchar_t>()));
        ~PathLocale() { boost::filesystem::path::imbue(previous); }
    } path_locale;
#endif
    TempFolder tmp;
    Slic3r::Model model;
    model.set_backup_path((tmp.root / "project").u8string());
    auto *object = model.add_object();
    object->add_instance();
    object->add_volume(Slic3r::make_cube(4, 4, 4));

    const std::string payload("a\n\0b\r\n", 6);
    const std::vector<std::string> names = {
        u8"Auxiliaries/Model Pictures/wk\u0142ad.webp",
        u8"Auxiliaries/Model Pictures/NQWE1_\uC6CC\uD130.webp",
        u8"Auxiliaries/Profile Pictures/7.00.25\u202fPM.webp",
        u8"Auxiliaries/Profile Pictures/ecr\u00e3.webp",
        u8"Auxiliaries/Model Pictures/Sni\u0301mek\u00a0obrazovky.webp",
    };
    for (const auto &name : names) {
        const auto path = tmp.root / "project" / fs::u8path(name);
        fs::create_directories(path.parent_path());
        REQUIRE(std::ofstream(path, std::ios::binary).write(payload.data(), payload.size()).good());
    }

    const auto project = (tmp.root / fs::u8path(u8"工程-\u0142.3mf")).u8string();
    auto config = Slic3r::DynamicPrintConfig::full_print_config();
    Slic3r::StoreParams params;
    params.path = project.c_str();
    params.model = &model;
    params.config = &config;
    params.strategy = Slic3r::SaveStrategy::Zip64 | Slic3r::SaveStrategy::Silence;
    REQUIRE(Slic3r::store_bbs_3mf(params));

    struct Reader {
        mz_zip_archive zip{};
        ~Reader() { mz_zip_end(&zip); }
    } reader;
    REQUIRE(mz_zip_reader_init_file(&reader.zip, project.c_str(), 0));
    for (const auto &name : names) {
        CAPTURE(name);
        const int index = mz_zip_reader_locate_file(&reader.zip, name.c_str(), nullptr, MZ_ZIP_FLAG_CASE_SENSITIVE);
        REQUIRE(index >= 0);
        const auto output = tmp.root / fs::u8path(name).filename();
        REQUIRE(mz_zip_reader_extract_to_file(&reader.zip, index, output.u8string().c_str(), 0));
        REQUIRE(fs::file_size(output) == payload.size());
        std::ifstream stream(output, std::ios::binary);
        std::string bytes(payload.size(), '\0');
        REQUIRE(stream.read(bytes.data(), bytes.size()).good());
        CHECK(bytes == payload);
    }
}

} // namespace
