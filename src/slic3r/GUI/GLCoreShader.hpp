#pragma once
#include <string>

namespace Slic3r {
// The shared 1.40 shaders use explicit vertex inputs but retain the legacy
// fragment output. Apple's core profile requires 1.50 and an explicit output.
// This changes declarations only, never lighting, depth or geometry math.
inline std::string gl_core_shader_source(std::string source, bool fragment)
{
    const auto version = source.find("#version 140");
    if (version != std::string::npos) source.replace(version, 12, "#version 150");
    if (fragment && source.find("gl_FragColor") != std::string::npos) {
        size_t position = 0;
        while ((position = source.find("gl_FragColor", position)) != std::string::npos) {
            source.replace(position, 12, "core_fragment_color");
            position += 19;
        }
        const auto line = source.find('\n', source.find("#version"));
        if (line != std::string::npos)
            source.insert(line + 1, "out vec4 core_fragment_color;\n");
    }
    return source;
}
}
