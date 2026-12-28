#include "../../src/slic3r/GUI/SoftwareWakeup.hpp"

#include <cstdlib>
#include <iostream>

using namespace Slic3r::GUI;

static void check(const std::vector<std::string>& inputs, const std::string& expected)
{
    const char* entry = wakeup_entry(wakeup_source(inputs));
    if (expected != (entry ? entry : "")) {
        std::cerr << "Unexpected source for " << (inputs.empty() ? "start" : inputs.front())
                  << ": expected '" << expected << "', got '" << (entry ? entry : "") << "'\n";
        std::exit(EXIT_FAILURE);
    }
}

int main()
{
    const std::string cp = "crealityprintlink://open?file=";
    const std::string printables = cp + "https://files.printables.com/models/a.3mf";
    const std::string cloud = cp + "https://file-cdn.creality.com/model/a.3mf";
    // Sanitized Creality Cloud argument observed in CP 8.0.0.6892.
    const std::string cloud_oss =
        "crealityprintlink://open/?file=https%3A%2F%2Finternal-creality-cn.oss-cn-hangzhou.aliyuncs.com"
        "%2Fmodels%2Fpart.3mf%3FExpires%3D1%26Signature%3Ddemo%252Bvalue";

    check({}, "direct");
    check({"part.stl", "second.3mf"}, "other");
    check({R"(C:\models\printables.com\part.3mf)"}, "other");
    check({printables}, "printables");
    // CP 8.0.0.6892 receives a percent-encoded HTTPS URL with a slash after "open".
    check({"crealityprintlink://open/?file=https%3A%2F%2Ffiles.printables.com%2Fmodels%2Fpart.stl"}, "printables");
    check({"prusaslicer://open/?file=https%3A%2F%2Fwww.PRINTABLES.com%2Ffile.stl%3Fx%3D1"}, "printables");
    check({cp + "http://printables.com:8080/part.stl"}, "printables");
    check({cp + "https://api.crealitycloud.cn/model?name=file.stl"}, "creality_cloud");
    check({cp + "https%3A%2F%2Fwww.crealitycloud.com%2Fmodel%2Fa.3mf"}, "creality_cloud");
    check({cloud}, "creality_cloud");
    check({cp + "https://file-cdn-dev.creality.com/model/a.3mf"}, "creality_cloud");
    check({cloud_oss}, "creality_cloud");
    check({cp + "https://FILE-CREALITY-DEV.oss-cn-hangzhou.aliyuncs.com/model.3mf"}, "creality_cloud");
    check({"crealityprintlink://open/?file=https%3A%2F%2Finternal-creality-usa.oss-us-east-1.aliyuncs.com"
           "%2Fmodels%2Fpart.3mf%3FExpires%3D1%26Signature%3Ddemo"}, "creality_cloud");
    check({cloud, cloud_oss}, "creality_cloud");
    check({printables, cloud_oss}, "unknown");

    check({cp + "https://other.oss-cn-hangzhou.aliyuncs.com/creality-model.3mf"}, "other");
    check({cp + "https://other-creality-cn.oss-cn-hangzhou.aliyuncs.com/model.3mf"}, "other");
    check({cp + "https://internal-creality-cn.oss-cn-hangzhou.aliyuncs.com.example.org/model.3mf"}, "other");
    check({cp + "https://internal-creality-cn.oss-cn-hangzhou.example.aliyuncs.com/model.3mf"}, "other");
    check({cp + "https://example.org/file?from=internal-creality-cn.oss-cn-hangzhou.aliyuncs.com"}, "other");

    check({cp + "https://notprintables.com/printables.com"}, "other");
    check({cp + "https://printables.com.example.org/file"}, "other");
    check({cp + "https://example.org/?from=https://crealitycloud.com"}, "other");
    check({cp + "https://file-cdn.creality.com.example.org/model/a.3mf"}, "other");
    check({cp + "https://printables.com@example.org/file"}, "");
    check({cp}, "");
    check({cp + "not-a-url"}, "");
    check({"crealityprintlink://user@open/?file=https://files.printables.com/part.stl"}, "");
    check({"crealityprintlink://open:8080/?file=https://files.printables.com/part.stl"}, "");
    check({cp + "file%3A%2F%2F%2Flocal.stl"}, "");
    check({"crealityprintlink://open?code=login"}, "");
    check({"crealityprintlink://open/?code=login&file=https://printables.com/"}, "");
    check({"minidump://file=crash.dmp"}, "");
    check({"https://open?file=https://printables.com/file"}, "");
    check({printables, printables}, "printables");
    check({printables, cloud}, "unknown");
    check({printables, "part.3mf"}, "unknown");
    std::cout << "Software wakeup sources passed\n";
}
