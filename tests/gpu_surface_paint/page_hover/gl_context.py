"""Small, owned WGL context for this Windows-only experimental test (no dependencies)."""
import ctypes as C
from ctypes import wintypes as W


class Context:
    def __init__(self):
        self.window = self.dc = self.rc = None
        self.buffer_sizes, self.texture_bytes = {}, 0
        self.buffers, self.programs, self.vaos, self.fbos, self.textures = [], [], [], [], []
        self.user, self.gdi, self.gl = C.WinDLL('user32'), C.WinDLL('gdi32'), C.WinDLL('opengl32')
        self.user.CreateWindowExW.argtypes = [W.DWORD, W.LPCWSTR, W.LPCWSTR, W.DWORD,
            C.c_int, C.c_int, C.c_int, C.c_int, W.HWND, W.HMENU, W.HINSTANCE, C.c_void_p]
        self.user.CreateWindowExW.restype = W.HWND
        self.user.GetDC.argtypes = [W.HWND]; self.user.GetDC.restype = W.HDC
        self.user.ReleaseDC.argtypes = [W.HWND, W.HDC]
        self.user.DestroyWindow.argtypes = [W.HWND]
        self.gl.wglCreateContext.argtypes = [W.HDC]; self.gl.wglCreateContext.restype = C.c_void_p
        self.gl.wglMakeCurrent.argtypes = [W.HDC, C.c_void_p]
        self.gl.wglDeleteContext.argtypes = [C.c_void_p]
        self.gl.wglGetProcAddress.argtypes = [C.c_char_p]; self.gl.wglGetProcAddress.restype = C.c_void_p
        self.window = self.user.CreateWindowExW(0, 'STATIC', 'Page hover test', 0x80000000,
            0, 0, 64, 64, None, None, None, None)
        if not self.window:
            raise RuntimeError('Cannot create owned hidden window')
        try:
            self.dc = self.user.GetDC(self.window)
            # PIXELFORMATDESCRIPTOR: fixed Win32 40-byte layout, RGBA, OpenGL, own window.
            import struct
            pfd = C.create_string_buffer(struct.pack('<HHI' + 'B'*20 + 'III',
                40, 1, 0x24, 0, 32, *([0]*11), 24, 8, 0, 0, 0, 0, 0, 0, 0, 0))
            self.gdi.ChoosePixelFormat.argtypes = [W.HDC, C.c_void_p]
            self.gdi.SetPixelFormat.argtypes = [W.HDC, C.c_int, C.c_void_p]
            fmt = self.gdi.ChoosePixelFormat(self.dc, pfd)
            if not fmt or not self.gdi.SetPixelFormat(self.dc, fmt, pfd):
                raise RuntimeError('Hardware pixel format unavailable')
            self.rc = self.gl.wglCreateContext(self.dc)
            if not self.rc or not self.gl.wglMakeCurrent(self.dc, self.rc):
                raise RuntimeError('Hardware WGL unavailable')
            u, i, f, p = C.c_uint, C.c_int, C.c_float, C.c_void_p
            signatures = {
                'GetString': (C.c_char_p, [u]), 'GetError': (u, []), 'GetIntegerv': (None, [u,p]),
                'GenBuffers': (None,[i,p]), 'DeleteBuffers': (None,[i,p]),
                'BindBuffer': (None,[u,u]), 'BindBufferBase': (None,[u,u,u]),
                'BufferData': (None,[u,C.c_ssize_t,p,u]),
                'GetBufferSubData': (None,[u,C.c_ssize_t,C.c_ssize_t,p]),
                'CreateShader': (u,[u]), 'ShaderSource': (None,[u,i,p,p]),
                'CompileShader': (None,[u]), 'GetShaderiv': (None,[u,u,p]),
                'GetShaderInfoLog': (None,[u,i,p,p]), 'DeleteShader': (None,[u]),
                'CreateProgram': (u,[]), 'AttachShader': (None,[u,u]), 'LinkProgram': (None,[u]),
                'GetProgramiv': (None,[u,u,p]), 'GetProgramInfoLog': (None,[u,i,p,p]),
                'DeleteProgram': (None,[u]), 'UseProgram': (None,[u]),
                'GetUniformLocation': (i,[u,C.c_char_p]), 'Uniform1ui': (None,[i,u]),
                'Uniform1i': (None,[i,i]), 'Uniform1f': (None,[i,f]),
                'Uniform2f': (None,[i,f,f]), 'Uniform4f': (None,[i,f,f,f,f]),
                'DispatchCompute': (None,[u,u,u]), 'MemoryBarrier': (None,[u]),
                'GenVertexArrays': (None,[i,p]), 'BindVertexArray': (None,[u]),
                'DeleteVertexArrays': (None,[i,p]), 'GenFramebuffers': (None,[i,p]),
                'BindFramebuffer': (None,[u,u]), 'DeleteFramebuffers': (None,[i,p]),
                'GenTextures': (None,[i,p]), 'BindTexture': (None,[u,u]),
                'TexImage2D': (None,[u,i,i,i,i,i,u,u,p]),
                'TexParameteri': (None,[u,u,i]), 'DeleteTextures': (None,[i,p]),
                'FramebufferTexture2D': (None,[u,u,u,u,i]), 'CheckFramebufferStatus': (u,[u]),
                'Viewport': (None,[i,i,i,i]), 'ClearColor': (None,[f,f,f,f]),
                'Clear': (None,[u]), 'DrawArrays': (None,[u,i,i]),
                'ReadPixels': (None,[i,i,i,i,u,u,p]), 'Finish': (None,[]),
                'Enable': (None,[u]), 'Disable': (None,[u]),
            }
            for name, (ret,args) in signatures.items():
                address = self.gl.wglGetProcAddress(('gl'+name).encode())
                if address in (None, 1, 2, 3, C.c_void_p(-1).value):
                    fn = getattr(self.gl, 'gl'+name)
                    fn.restype, fn.argtypes = ret, args
                else:
                    fn = C.WINFUNCTYPE(ret,*args)(address)
                setattr(self, name, fn)
            self.renderer = self.GetString(0x1F01).decode()
            self.version = self.GetString(0x1F02).decode()
            if any(s in self.renderer.lower() for s in
                   ('llvmpipe','softpipe','swrast','swiftshader','software','gdi generic')):
                raise RuntimeError('Software renderer cannot certify GPU execution')
            major, minor = C.c_int(), C.c_int()
            self.GetIntegerv(0x821B,C.byref(major)); self.GetIntegerv(0x821C,C.byref(minor))
            if (major.value,minor.value) < (4,3):
                raise RuntimeError('Prototype requires hardware OpenGL 4.3')
        except BaseException:
            self.close()
            raise

    def check(self):
        code = self.GetError()
        if code:
            raise RuntimeError(f'GL error 0x{code:x}')

    def program(self, stages):
        program = self.CreateProgram(); self.programs.append(program)
        for kind, text in stages:
            shader = self.CreateShader(kind)
            try:
                source = C.c_char_p(text.encode())
                self.ShaderSource(shader,1,C.byref(source),None); self.CompileShader(shader)
                ok = C.c_int(); self.GetShaderiv(shader,0x8B81,C.byref(ok))
                if not ok.value:
                    log = C.create_string_buffer(16384)
                    self.GetShaderInfoLog(shader,len(log),None,log)
                    raise RuntimeError(log.value.decode())
                self.AttachShader(program,shader)
            finally:
                self.DeleteShader(shader)
        self.LinkProgram(program)
        ok = C.c_int(); self.GetProgramiv(program,0x8B82,C.byref(ok))
        if not ok.value:
            log = C.create_string_buffer(16384)
            self.GetProgramInfoLog(program,len(log),None,log)
            raise RuntimeError(log.value.decode())
        self.check()
        return program

    def buffer(self, binding, payload):
        handle = C.c_uint(); self.GenBuffers(1,C.byref(handle)); self.buffers.append(handle.value)
        self.BindBuffer(0x90D2,handle.value)
        data = C.create_string_buffer(payload or bytes(16))
        self.BufferData(0x90D2,len(payload) or 16,data,0x88E8)
        self.buffer_sizes[handle.value] = max(16,len(payload))
        self.BindBufferBase(0x90D2,binding,handle.value); self.check()
        return handle.value

    def read(self, handle, size):
        result = C.create_string_buffer(size)
        self.BindBuffer(0x90D2,handle); self.GetBufferSubData(0x90D2,0,size,result)
        self.check()
        return result.raw

    def delete_buffers(self, handles):
        if handles:
            self.DeleteBuffers(len(handles),(C.c_uint*len(handles))(*handles))
            for handle in handles:
                self.buffer_sizes.pop(handle, None)
            removed = set(handles)
            self.buffers[:] = [h for h in self.buffers if h not in removed]

    def release_buffers(self):
        if self.buffers:
            self.DeleteBuffers(len(self.buffers),(C.c_uint*len(self.buffers))(*self.buffers))
            self.buffers.clear()

    def close(self):
        if self.rc:
            if hasattr(self,'DeleteBuffers'):
                self.release_buffers()
                for program in self.programs:
                    self.DeleteProgram(program)
                for collection,deleter in ((self.vaos,self.DeleteVertexArrays),
                    (self.fbos,self.DeleteFramebuffers),(self.textures,self.DeleteTextures)):
                    if collection:
                        deleter(len(collection),(C.c_uint*len(collection))(*collection))
            self.gl.wglMakeCurrent(None,None); self.gl.wglDeleteContext(self.rc)
            self.rc = None
        if self.dc:
            self.user.ReleaseDC(self.window,self.dc); self.dc = None
        if self.window:
            self.user.DestroyWindow(self.window); self.window = None

    def __enter__(self):
        return self

    def __exit__(self,*_):
        self.close()
