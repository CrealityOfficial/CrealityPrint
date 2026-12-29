@echo off
setlocal
if "%~1"=="" exit /b 2
if not exist src\glad\src\gl.c exit /b 2
set "probe_build_directory=%~f1"
if exist "%probe_build_directory%" exit /b 2
mkdir "%probe_build_directory%"
if errorlevel 1 exit /b 1
call "C:\Program Files\Microsoft Visual Studio\2022\Professional\Common7\Tools\VsDevCmd.bat" -arch=x64 >nul
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /EHsc /W3 /I. /Isrc /Isrc/glad/include /Idep_Release/usr/local/include /c tests/gpu_surface_paint/page_hover/host/test_cpu_page_gpu_probe_complete.cpp /Fo"%probe_build_directory%\main.obj"
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /EHsc /W3 /Isrc /c src/libslic3r/SurfacePaint/SurfacePaintHostMemory.cpp /Fo"%probe_build_directory%\host.obj"
if errorlevel 1 exit /b 1
cl /nologo /TC /Isrc/glad/include /c src/glad/src/gl.c /Fo"%probe_build_directory%\gl.obj"
if errorlevel 1 exit /b 1
link /nologo "%probe_build_directory%\main.obj" "%probe_build_directory%\host.obj" "%probe_build_directory%\gl.obj" opengl32.lib user32.lib gdi32.lib /out:"%probe_build_directory%\smoke.exe"
exit /b %errorlevel%
