#pragma once

#include <glad/gl.h>
#include <cstdint>

// A paint-local API boundary, never a replacement of the application's GL
// dispatch table. Buffer names still belong to the current GL context. Metal
// mirrors are private, retained through completion and charged to the host
// ledger. Only completed results may be handed to the GL renderer.
namespace Slic3r::GUI::paint_compute {
#ifdef __APPLE__
bool available();
bool platform_supported();
const char* backend_name();
void set_physical_memory_limit(uint64_t bytes);
// Render thread, after sampling the current budget. Zero also covers devices
// where the Metal ledger cannot supply a shared-memory bound for GL.
uint64_t unified_memory_headroom();
void DeleteBuffers(GLsizei n, const GLuint* buffers);
void BindBuffer(GLenum target, GLuint buffer);
void BufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage);
void BufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void* data);
void GetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, void* data);
void CopyBufferSubData(GLenum read, GLenum write, GLintptr ro, GLintptr wo, GLsizeiptr size);
void ClearBufferData(GLenum target, GLenum internalformat, GLenum format, GLenum type, const void* data);
void ClearBufferSubData(GLenum target, GLenum internalformat, GLintptr offset, GLsizeiptr size,
    GLenum format, GLenum type, const void* data);
void BindBufferBase(GLenum target, GLuint index, GLuint buffer);
void BindBufferRange(GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size);
void GetBufferParameteri64v(GLenum target, GLenum pname, GLint64* value);
void GetBufferParameteriv(GLenum target, GLenum pname, GLint* value);
void GetIntegerv(GLenum pname, GLint* value);
void GetInteger64v(GLenum pname, GLint64* value);
void GetIntegeri_v(GLenum pname, GLuint index, GLint* value);
void GetInteger64i_v(GLenum pname, GLuint index, GLint64* value);
GLenum GetError();
void UseProgram(GLuint program);
GLint GetUniformLocation(GLuint program, const GLchar* name);
void GetUniformuiv(GLuint program, GLint location, GLuint* value);
void Uniform1ui(GLint location, GLuint value);
void Uniform1i(GLint location, GLint value);
GLuint GetProgramResourceIndex(GLuint program, GLenum type, const GLchar* name);
void GetProgramResourceiv(GLuint program, GLenum type, GLuint index, GLsizei count,
    const GLenum* properties, GLsizei capacity, GLsizei* length, GLint* values);
void DispatchCompute(GLuint x, GLuint y, GLuint z);
void DispatchComputeIndirect(GLintptr offset);
void MemoryBarrier(GLbitfield barriers);
GLsync FenceSync(GLenum condition, GLbitfield flags);
GLenum ClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout);
void DeleteSync(GLsync sync);
void Flush();
void TexBuffer(GLenum target, GLenum format, GLuint buffer);
void DeleteTextures(GLsizei count, const GLuint* textures);
void DrawArrays(GLenum mode, GLint first, GLsizei count);
void DrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices);
void MultiDrawArrays(GLenum mode, const GLint* first, const GLsizei* count, GLsizei drawcount);
// All paint GL draw entry points call this; exposed for the native regression.
bool prepare_render();
#else
inline bool available() { return GLAD_GL_VERSION_4_3 != 0; }
inline const char* backend_name() { return "opengl"; }
inline bool prepare_render() { return true; }
#define PAINT_GL_ALIAS(name) inline auto& name = gl##name;
PAINT_GL_ALIAS(DeleteBuffers)
PAINT_GL_ALIAS(BindBuffer)
PAINT_GL_ALIAS(BufferData)
PAINT_GL_ALIAS(BufferSubData)
PAINT_GL_ALIAS(GetBufferSubData)
PAINT_GL_ALIAS(CopyBufferSubData)
PAINT_GL_ALIAS(ClearBufferData)
PAINT_GL_ALIAS(ClearBufferSubData)
PAINT_GL_ALIAS(BindBufferBase)
PAINT_GL_ALIAS(BindBufferRange)
PAINT_GL_ALIAS(GetBufferParameteri64v)
PAINT_GL_ALIAS(GetBufferParameteriv)
PAINT_GL_ALIAS(GetIntegerv)
PAINT_GL_ALIAS(GetInteger64v)
PAINT_GL_ALIAS(GetIntegeri_v)
PAINT_GL_ALIAS(GetInteger64i_v)
PAINT_GL_ALIAS(GetError)
PAINT_GL_ALIAS(UseProgram)
PAINT_GL_ALIAS(GetUniformLocation)
PAINT_GL_ALIAS(GetUniformuiv)
PAINT_GL_ALIAS(Uniform1ui)
PAINT_GL_ALIAS(Uniform1i)
PAINT_GL_ALIAS(GetProgramResourceIndex)
PAINT_GL_ALIAS(GetProgramResourceiv)
PAINT_GL_ALIAS(DispatchCompute)
PAINT_GL_ALIAS(DispatchComputeIndirect)
PAINT_GL_ALIAS(MemoryBarrier)
PAINT_GL_ALIAS(FenceSync)
PAINT_GL_ALIAS(ClientWaitSync)
PAINT_GL_ALIAS(DeleteSync)
PAINT_GL_ALIAS(Flush)
PAINT_GL_ALIAS(TexBuffer)
PAINT_GL_ALIAS(DeleteTextures)
PAINT_GL_ALIAS(DrawArrays)
PAINT_GL_ALIAS(DrawElements)
PAINT_GL_ALIAS(MultiDrawArrays)
#undef PAINT_GL_ALIAS
#endif
}
