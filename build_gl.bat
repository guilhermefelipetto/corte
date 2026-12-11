@echo off
rem Test build of the Linux backend (SDL2 + OpenGL + FFmpeg) on Windows: build_gl\corte_gl.exe
rem Needs the SDL2 VC dev package and an FFmpeg shared dev build in %LOCALAPPDATA%\corte-deps (or CORTE_DEPS).
setlocal
cd /d "%~dp0"
if "%CORTE_DEPS%"=="" set "CORTE_DEPS=%LOCALAPPDATA%\corte-deps"
set "SDL=%CORTE_DEPS%\SDL2-2.32.10"
for /d %%d in ("%CORTE_DEPS%\ffmpeg-*shared*") do set "FF=%%d"
if not exist "%SDL%\include\SDL.h" ( echo SDL2 nao encontrado em %SDL% & exit /b 1 )
if not exist "%FF%\include\libavcodec\avcodec.h" ( echo FFmpeg nao encontrado em %CORTE_DEPS% & exit /b 1 )
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`call "%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build_gl\obj mkdir build_gl\obj
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /MP /utf-8 /DCORTE_GL /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS ^
   /I"%SDL%\include" /I"%FF%\include" ^
   src\*.cpp src\sdl\*.cpp src\win\platform_win.cpp src\win\font_gdi.cpp /Fobuild_gl\obj\ /Fe:build_gl\corte_gl.exe ^
   /link /SUBSYSTEM:CONSOLE /LIBPATH:"%SDL%\lib\x64" /LIBPATH:"%FF%\lib" SDL2.lib avformat.lib avcodec.lib avutil.lib swresample.lib swscale.lib ^
   user32.lib gdi32.lib ole32.lib shell32.lib
if errorlevel 1 exit /b 1
copy /y "%SDL%\lib\x64\SDL2.dll" build_gl\ >nul
copy /y "%FF%\bin\*.dll" build_gl\ >nul
echo OK: build_gl\corte_gl.exe
