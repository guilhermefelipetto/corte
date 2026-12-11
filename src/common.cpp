#include "common.h"
#include <cstdarg>

#ifdef _WIN32
std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring exeDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf, n);
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? L"." : p.substr(0, k);
}
#else
#include <unistd.h>
// wchar_t is UTF-32 here
std::string narrow(const std::wstring& w) {
    std::string s;
    s.reserve(w.size());
    for (wchar_t wc : w) {
        uint32_t c = (uint32_t)wc;
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { s += (char)(0xE0 | (c >> 12)); s += (char)(0x80 | ((c >> 6) & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
        else { s += (char)(0xF0 | (c >> 18)); s += (char)(0x80 | ((c >> 12) & 0x3F)); s += (char)(0x80 | ((c >> 6) & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
    }
    return s;
}

std::wstring widen(const std::string& s) {
    std::wstring w;
    w.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp = '?';
        int n = 1;
        if (c < 0x80) cp = c;
        else if ((c >> 5) == 6 && i + 1 < s.size()) { cp = ((c & 0x1F) << 6) | (s[i + 1] & 0x3F); n = 2; }
        else if ((c >> 4) == 14 && i + 2 < s.size()) { cp = ((c & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F); n = 3; }
        else if ((c >> 3) == 30 && i + 3 < s.size()) {
            cp = ((c & 0x07) << 18) | ((s[i + 1] & 0x3F) << 12) | ((s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F);
            n = 4;
        }
        w += (wchar_t)cp;
        i += n;
    }
    return w;
}

std::wstring exeDir() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return L".";
    std::string p(buf, (size_t)n);
    size_t k = p.find_last_of('/');
    return widen(k == std::string::npos ? std::string(".") : p.substr(0, k));
}
#endif

static FILE* gLog = nullptr;
static std::mutex gLogMx;

void logInit(const std::wstring& path) {
    std::lock_guard<std::mutex> lk(gLogMx);
    if (gLog) fclose(gLog);
    gLog = plat::open(path, "w");
}

void logf(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(gLogMx);
#ifdef _WIN32
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
#endif
    if (gLog) {
        fputs(buf, gLog);
        fputc('\n', gLog);
        fflush(gLog);
    }
}

double nowSec() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string timecode(double t, double fps) {
    if (t < 0) t = 0;
    if (fps <= 0) fps = 30;
    long long frames = (long long)std::floor(t * fps + 1e-6);
    int ifps = (int)std::lround(fps);
    if (ifps < 1) ifps = 1;
    long long totalSec = (long long)std::floor((double)frames / fps + 1e-9);
    int ff = (int)(frames - (long long)std::llround(totalSec * fps));
    if (ff < 0) ff = 0;
    if (ff >= ifps) ff = ifps - 1;
    int s = (int)(totalSec % 60), m = (int)((totalSec / 60) % 60), h = (int)(totalSec / 3600);
    char buf[64];
    if (h > 0) snprintf(buf, sizeof(buf), "%d:%02d:%02d:%02d", h, m, s, ff);
    else snprintf(buf, sizeof(buf), "%02d:%02d:%02d", m, s, ff);
    return buf;
}

std::string shortDuration(double t) {
    if (t <= 0) return "-";
    long long s = (long long)std::floor(t + 0.5);
    char buf[32];
    if (s >= 3600) snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld", s / 3600, (s / 60) % 60, s % 60);
    else if (t < 10) snprintf(buf, sizeof(buf), "%.1fs", t);
    else snprintf(buf, sizeof(buf), "%lld:%02lld", s / 60, s % 60);
    return buf;
}

std::string fileNameOf(const std::wstring& path) {
    size_t k = path.find_last_of(L"\\/");
    return narrow(k == std::wstring::npos ? path : path.substr(k + 1));
}

std::string lowerExt(const std::wstring& path) {
    size_t k = path.find_last_of(L'.');
    if (k == std::wstring::npos) return {};
    std::string e = narrow(path.substr(k + 1));
    for (auto& c : e) c = (char)tolower((unsigned char)c);
    return e;
}
