#include <catch2/catch.hpp>
#include <expat.h>

TEST_CASE("3MF import links Expat 2.7.0 or newer", "[3mf][expat]")
{
    // FindEXPAT checks the headers. An incremental build may still link an old library.
    const XML_Expat_Version version = XML_ExpatVersionInfo();
    INFO(XML_ExpatVersion());
    const bool supported = version.major > 2 || (version.major == 2 && version.minor >= 7);
    REQUIRE(supported);
}
