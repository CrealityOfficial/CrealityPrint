@echo off
setlocal
if "%~1"=="" exit /b 2
set "fill_batch_build_directory=%~f1"
if exist "%fill_batch_build_directory%" exit /b 2
mkdir "%fill_batch_build_directory%"
if errorlevel 1 exit /b 1
call "C:\Program Files\Microsoft Visual Studio\2022\Professional\Common7\Tools\VsDevCmd.bat" -arch=x64 >nul
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /EHsc /W3 /DBOOST_ALL_NO_LIB /I. /Isrc /Isrc/glad/include /Idep_Release/usr/local/include /Isrc/eigen /Idep_Release/usr/local/include/boost-1_84 /Iout/vscode-win-release/build/src/libslic3r /c tests/gpu_surface_paint/page_hover/host/test_cpu_page_fill_batch.cpp /Fo"%fill_batch_build_directory%\main.obj"
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /EHsc /W3 /Isrc /Idep_Release/usr/local/include /c src/libslic3r/SurfacePaint/SurfacePaintHostMemory.cpp /Fo"%fill_batch_build_directory%\host.obj"
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /EHsc /W3 /DBOOST_ALL_NO_LIB /Isrc /Isrc/eigen /Idep_Release/usr/local/include /Idep_Release/usr/local/include/boost-1_84 /Iout/vscode-win-release/build/src/libslic3r /c src/libslic3r/SurfacePaint/SurfacePaintCoverage.cpp /Fo"%fill_batch_build_directory%\types.obj"
if errorlevel 1 exit /b 1
link /nologo "%fill_batch_build_directory%\main.obj" "%fill_batch_build_directory%\host.obj" "%fill_batch_build_directory%\types.obj" /out:"%fill_batch_build_directory%\fill-batch.exe"
exit /b %errorlevel%
