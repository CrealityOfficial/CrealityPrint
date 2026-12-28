#pragma once
#include <glad/gl.h>
#include "slic3r/GUI/GpuSurfacePaint/Compute/ComputeLifecycle.hpp"
#include <stdexcept>
#include <algorithm>
#include <cctype>
#include <string>
#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <OpenGL/OpenGL.h>
#include <dlfcn.h>
#else
#include <EGL/egl.h>
#endif

// A test owns this context and its hidden surface only. No desktop automation,
// installed application settings, unrelated processes or software GPU override.
class NativeComputeContext {
public:
    NativeComputeContext() {
#ifdef _WIN32
        WNDCLASSW wc{};
        wc.style = CS_OWNDC; wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"PaintNativeComputeTest";
        RegisterClassW(&wc);
        window = CreateWindowW(wc.lpszClassName, L"", WS_POPUP, 0, 0, 32, 32,
            nullptr, nullptr, wc.hInstance, nullptr);
        dc = GetDC(window);
        PIXELFORMATDESCRIPTOR pfd{};
        pfd.nSize = sizeof(pfd); pfd.nVersion = 1;
        pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL;
        pfd.iPixelType = PFD_TYPE_RGBA; pfd.cColorBits = 32;
        const int format = ChoosePixelFormat(dc, &pfd);
        require(format && SetPixelFormat(dc, format, &pfd));
        context = wglCreateContext(dc);
        require(context && wglMakeCurrent(dc, context));
        require(gladLoadGL([](const char* name) -> GLADapiproc {
            auto p = wglGetProcAddress(name);
            if (!p || p == reinterpret_cast<PROC>(1) || p == reinterpret_cast<PROC>(2) ||
                p == reinterpret_cast<PROC>(3) || p == reinterpret_cast<PROC>(-1))
                p = GetProcAddress(GetModuleHandleW(L"opengl32.dll"), name);
            return reinterpret_cast<GLADapiproc>(p);
        }) != 0);
#elif defined(__APPLE__)
        const CGLPixelFormatAttribute attributes[] = {kCGLPFAOpenGLProfile,
            CGLPixelFormatAttribute(kCGLOGLPVersion_3_2_Core), kCGLPFAAccelerated,
            CGLPixelFormatAttribute(0)};
        CGLPixelFormatObj format = nullptr;
        GLint count = 0;
        require(CGLChoosePixelFormat(attributes, &format, &count) == kCGLNoError && count > 0);
        const CGLError result = CGLCreateContext(format, nullptr, &context);
        CGLDestroyPixelFormat(format);
        require(result == kCGLNoError && CGLSetCurrentContext(context) == kCGLNoError);
        require(gladLoadGL([](const char* name) -> GLADapiproc {
            return reinterpret_cast<GLADapiproc>(dlsym(RTLD_DEFAULT, name));
        }) != 0);
#else
        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        require(display != EGL_NO_DISPLAY && eglInitialize(display, nullptr, nullptr));
        require(eglBindAPI(EGL_OPENGL_API));
        const EGLint attributes[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8, EGL_NONE};
        EGLConfig config{}; EGLint count = 0;
        require(eglChooseConfig(display, attributes, &config, 1, &count) && count == 1);
        const EGLint surface_attributes[] = {EGL_WIDTH, 32, EGL_HEIGHT, 32, EGL_NONE};
        surface = eglCreatePbufferSurface(display, config, surface_attributes);
        const EGLint context_attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 4,
            EGL_CONTEXT_MINOR_VERSION, 3, EGL_NONE};
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
        require(surface != EGL_NO_SURFACE && context != EGL_NO_CONTEXT &&
            eglMakeCurrent(display, surface, surface, context));
        require(gladLoadGL([](const char* name) -> GLADapiproc {
            return reinterpret_cast<GLADapiproc>(eglGetProcAddress(name));
        }) != 0);
#endif
        Slic3r::GUI::paint_compute::register_context_owner(this);
        const auto* renderer = glGetString(GL_RENDERER);
        require(renderer != nullptr);
        std::string identity(reinterpret_cast<const char*>(renderer));
        std::transform(identity.begin(), identity.end(), identity.begin(),
            [](unsigned char c) { return char(std::tolower(c)); });
        for (const char* software : {"llvmpipe", "softpipe", "swrast", "swiftshader", "software", "gdi generic"})
            if (identity.find(software) != std::string::npos)
                throw std::runtime_error("software renderer cannot certify GPU execution");
    }
    ~NativeComputeContext() {
#ifdef _WIN32
        wglMakeCurrent(nullptr, nullptr);
        if (context) wglDeleteContext(context);
        if (dc) ReleaseDC(window, dc);
        if (window) DestroyWindow(window);
#elif defined(__APPLE__)
        CGLSetCurrentContext(nullptr);
        if (context) CGLDestroyContext(context);
        Slic3r::GUI::paint_compute::context_destroyed(this);
#else
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
        if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
        if (display != EGL_NO_DISPLAY) eglTerminate(display);
#endif
    }
    NativeComputeContext(const NativeComputeContext&) = delete;
    NativeComputeContext& operator=(const NativeComputeContext&) = delete;
private:
    static void require(bool ok) { if (!ok) throw std::runtime_error("hardware compute context unavailable"); }
#ifdef _WIN32
    HWND window = nullptr; HDC dc = nullptr; HGLRC context = nullptr;
#elif defined(__APPLE__)
    CGLContextObj context = nullptr;
#else
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
#endif
};
