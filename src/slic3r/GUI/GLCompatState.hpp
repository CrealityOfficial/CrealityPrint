#pragma once
#include <glad/gl.h>
#include <array>
#include <vector>

namespace Slic3r::GUI {
inline bool gl_uses_core_profile() {
#ifdef __APPLE__
    return GLAD_GL_VERSION_3_2 != 0;
#else
    return false;
#endif
}
// Replaces the small set of legacy attribute-stack scopes still used by GUI
// overlays. Capture/restore state explicitly on Apple's core context.
struct GLCompatAttributes {
    static constexpr std::array<GLenum, 18> caps = {GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST,
        GL_SCISSOR_TEST, GL_STENCIL_TEST, GL_MULTISAMPLE, GL_FRAMEBUFFER_SRGB,
        GL_POLYGON_OFFSET_FILL, GL_POLYGON_OFFSET_LINE, GL_POLYGON_OFFSET_POINT,
        GL_SAMPLE_ALPHA_TO_COVERAGE, GL_SAMPLE_ALPHA_TO_ONE, GL_SAMPLE_COVERAGE,
        GL_COLOR_LOGIC_OP, GL_DITHER, GL_PROGRAM_POINT_SIZE, GL_RASTERIZER_DISCARD, GL_DEPTH_CLAMP};
    std::array<GLboolean, caps.size()> enabled{};
    std::array<GLboolean, 4> color_mask{};
    std::array<GLint, 6> blend{};
    bool color = false;
};
inline std::vector<GLCompatAttributes>& gl_compat_attributes() {
    static thread_local std::vector<GLCompatAttributes> stack;
    return stack;
}
inline void gl_compat_push_attrib(GLbitfield mask) {
    if (!gl_uses_core_profile()) { glPushAttrib(mask); return; }
    GLCompatAttributes state;
    for (size_t i = 0; i < state.caps.size(); ++i) state.enabled[i] = glIsEnabled(state.caps[i]);
    state.color = (mask & GL_COLOR_BUFFER_BIT) != 0;
    if (state.color) {
        const GLenum names[] = {GL_BLEND_SRC_RGB, GL_BLEND_DST_RGB, GL_BLEND_SRC_ALPHA,
            GL_BLEND_DST_ALPHA, GL_BLEND_EQUATION_RGB, GL_BLEND_EQUATION_ALPHA};
        for (size_t i = 0; i < state.blend.size(); ++i) glGetIntegerv(names[i], &state.blend[i]);
        glGetBooleanv(GL_COLOR_WRITEMASK, state.color_mask.data());
    }
    gl_compat_attributes().push_back(state);
}
inline void gl_compat_pop_attrib() {
    if (!gl_uses_core_profile()) { glPopAttrib(); return; }
    auto& stack = gl_compat_attributes();
    if (stack.empty()) return;
    const auto state = stack.back(); stack.pop_back();
    for (size_t i = 0; i < state.caps.size(); ++i)
        if (state.enabled[i]) glEnable(state.caps[i]); else glDisable(state.caps[i]);
    if (state.color) {
        glBlendFuncSeparate(state.blend[0], state.blend[1], state.blend[2], state.blend[3]);
        glBlendEquationSeparate(state.blend[4], state.blend[5]);
        glColorMask(state.color_mask[0], state.color_mask[1], state.color_mask[2], state.color_mask[3]);
    }
}
}
