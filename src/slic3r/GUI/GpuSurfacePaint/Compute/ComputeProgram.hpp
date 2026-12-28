#pragma once

#include "slic3r/GUI/GLShader.hpp"
#include <glad/gl.h>

namespace Slic3r::GUI {
#ifndef __APPLE__
// Keep the existing GL program and compiler on Windows/Linux.
using GpuPaintComputeProgram = Slic3r::GLShaderProgram;
#else
class GpuPaintComputeProgram {
public:
    using EShaderType = Slic3r::GLShaderProgram::EShaderType;
    using ShaderFilenames = Slic3r::GLShaderProgram::ShaderFilenames;
    GpuPaintComputeProgram() = default;
    ~GpuPaintComputeProgram();
    GpuPaintComputeProgram(const GpuPaintComputeProgram&) = delete;
    GpuPaintComputeProgram& operator=(const GpuPaintComputeProgram&) = delete;
    bool init_from_files(const std::string& name, const ShaderFilenames& files,
        std::initializer_list<std::string_view> defines = {});
    GLuint get_id() const { return m_id; }
private:
    GLuint m_id = 0;
    void* m_context = nullptr;
};
#endif
}
