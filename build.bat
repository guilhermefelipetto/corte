@echo off
rem Windows native build: Direct3D 11 + Media Foundation + XAudio2 (src + src\win).
setlocal
cd /d "%~dp0"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`call "%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo Visual Studio C++ Build Tools nao encontrado.
    exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "OUT=%~1"
if "%OUT%"=="" set "OUT=corte.exe"
if not exist build\win mkdir build\win
cl /nologo /std:c++20 /O2 /EHsc /W3 /MT /MP /utf-8 /DCORTE_D3D11 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS ^
   src\*.cpp src\win\*.cpp /Fobuild\win\ /Fe:%OUT% ^
   /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib d3d11.lib dxgi.lib d3dcompiler.lib ole32.lib oleaut32.lib windowscodecs.lib ^
   shell32.lib xaudio2.lib mfplat.lib mfreadwrite.lib mfuuid.lib propsys.lib shcore.lib
if errorlevel 1 exit /b 1
echo OK: %OUT%
