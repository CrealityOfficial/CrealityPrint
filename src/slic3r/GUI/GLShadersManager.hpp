#ifndef slic3r_GLShadersManager_hpp_
#define slic3r_GLShadersManager_hpp_

#include "GLShader.hpp"

#include <vector>
#include <string>
#include <memory>

namespace Slic3r {

class GLShadersManager
{
    struct LazyShaderProgram
    {
        std::string                      name;
        GLShaderProgram::ShaderFilenames filenames;
        bool                             initialization_failed{false};
    };

    std::vector<std::unique_ptr<GLShaderProgram>> m_shaders;
    std::vector<LazyShaderProgram>                m_lazy_shaders;

public:
    std::pair<bool, std::string> init();
    // call this method before to release the OpenGL context
    void shutdown();

    bool has_valid_programs() const;

    // returns nullptr if not found
    GLShaderProgram* get_shader(const std::string& shader_name);

    // returns currently active shader, nullptr if none
    GLShaderProgram* get_current_shader();

	void bind_shader(const GLShaderProgram* p_shader);

    void unbind_shader();
};

} // namespace Slic3r

#endif //  slic3r_GLShadersManager_hpp_
