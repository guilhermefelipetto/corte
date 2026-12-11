#pragma once
// Shared by every build. Backends:
//   CORTE_D3D11  Windows native: Direct3D 11 + Media Foundation + XAudio2 (src/win)
//   CORTE_GL     SDL2 + OpenGL 3.3 + FFmpeg (src/sdl): the Linux build, also buildable on Windows for testing
// Platform services (files, dialogs, processes) come from src/win/platform_win.cpp or src/posix/platform_posix.cpp.
#if !defined(CORTE_D3D11) && !defined(CORTE_GL)
#error "defina CORTE_D3D11 ou CORTE_GL"
#endif

#ifdef _WIN32
#include <windows.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;
#endif
#ifdef CORTE_D3D11
#include <d3d11_4.h>
#include <dxgi1_3.h>
#endif

#include <string>
#include <cstdlib>
#include <cctype>
#include <cwchar>
#include <cwctype>
#include <vector>
#include <memory>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <algorithm>
#include <functional>
#include <unordered_map>
#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <future>

#ifndef _WIN32
// The few Win32 names the shared code uses, so it compiles unchanged on Linux.
using HWND = void*;
// Linux paths are case-sensitive: the "same file" check is an exact compare there
inline int _wcsicmp(const wchar_t* a, const wchar_t* b) { return wcscmp(a, b); }
inline void Sleep(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
// Virtual-key codes (same values as Windows); the SDL front end translates key events into these.
enum : int {
    VK_BACK = 0x08, VK_TAB = 0x09, VK_RETURN = 0x0D, VK_SHIFT = 0x10, VK_CONTROL = 0x11, VK_MENU = 0x12,
    VK_ESCAPE = 0x1B, VK_SPACE = 0x20, VK_END = 0x23, VK_HOME = 0x24, VK_LEFT = 0x25, VK_UP = 0x26,
    VK_RIGHT = 0x27, VK_DOWN = 0x28, VK_DELETE = 0x2E, VK_ADD = 0x6B, VK_SUBTRACT = 0x6D, VK_F4 = 0x73,
    VK_OEM_PLUS = 0xBB, VK_OEM_MINUS = 0xBD,
};
#endif

std::string narrow(const std::wstring& w);    // UTF-16/32 -> UTF-8
std::wstring widen(const std::string& s);     // UTF-8 -> wide
std::wstring exeDir();
void logInit(const std::wstring& path);
void logf(const char* fmt, ...);
double nowSec();
// "MM:SS:FF" (or "H:MM:SS:FF" past one hour)
std::string timecode(double t, double fps);
// "1:23" style duration
std::string shortDuration(double t);
std::string fileNameOf(const std::wstring& path);
std::string lowerExt(const std::wstring& path);

template <class T> T clampv(T v, T lo, T hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---- platform services (platform_win.cpp / platform_posix.cpp)
namespace plat {
#ifdef _WIN32
constexpr wchar_t kSep = L'\\';
#else
constexpr wchar_t kSep = L'/';
#endif
std::wstring appDataDir();   // %LOCALAPPDATA%\Corte  |  ~/.local/share/corte (created)
std::wstring tempDir();      // with a trailing separator
bool exists(const std::wstring& p);
bool isDir(const std::wstring& p);
bool removeFile(const std::wstring& p);
bool renameReplace(const std::wstring& from, const std::wstring& to);
void makeDir(const std::wstring& p);
long long fileSize(const std::wstring& p);   // -1 if missing
double mtime(const std::wstring& p);         // seconds since 1970, 0 if missing
void touch(const std::wstring& p);           // mtime = now
struct Entry { std::wstring name; double mtime = 0; long long size = 0; };
std::vector<Entry> list(const std::wstring& dir, const std::wstring& suffix);   // files ending in suffix (any case)
FILE* open(const std::wstring& p, const char* mode);
unsigned pid();
bool processAlive(unsigned pid);
std::string localTime(double t);             // "dd/mm hh:mm"
// Dialogs (owner = the main window handle; may be null)
struct Filter { std::wstring name, pattern; };   // pattern like L"*.mp4;*.mov"
bool fileDialog(void* owner, bool save, bool multi, const std::vector<Filter>& f, const wchar_t* defExt,
                const wchar_t* defName, std::vector<std::wstring>& out);
int ask(void* owner, const std::wstring& text, bool withCancel);   // 1 yes, 0 no, -1 cancel
void reveal(const std::wstring& path);       // show the file in the file manager
}
