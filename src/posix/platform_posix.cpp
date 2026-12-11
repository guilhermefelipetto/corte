// Platform services on Linux (files, dialogs via zenity/kdialog, processes). Paths are UTF-8 underneath.
#include "../common.h"
#include "../sdl/gl.h"
#include <cerrno>
#include <csignal>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace plat {

static std::string u8(const std::wstring& w) { return narrow(w); }

static void mkdirs(const std::string& p) {
    std::string cur;
    for (size_t i = 0; i < p.size(); i++) {
        cur += p[i];
        if ((p[i] == '/' && i > 0) || i + 1 == p.size()) mkdir(cur.c_str(), 0755);
    }
}

std::wstring appDataDir() {
    static std::wstring dir;
    if (!dir.empty()) return dir;
    std::string base;
    if (const char* x = getenv("XDG_DATA_HOME"); x && *x) base = x;
    else if (const char* h = getenv("HOME"); h && *h) base = std::string(h) + "/.local/share";
    else base = "/tmp";
    std::string d = base + "/corte";
    mkdirs(d);
    dir = widen(d);
    return dir;
}

std::wstring tempDir() {
    const char* t = getenv("TMPDIR");
    std::string d = t && *t ? t : "/tmp";
    if (d.back() != '/') d += '/';
    return widen(d);
}

bool exists(const std::wstring& p) {
    struct stat st;
    return stat(u8(p).c_str(), &st) == 0;
}

bool isDir(const std::wstring& p) {
    struct stat st;
    return stat(u8(p).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool removeFile(const std::wstring& p) { return unlink(u8(p).c_str()) == 0; }

bool renameReplace(const std::wstring& from, const std::wstring& to) { return rename(u8(from).c_str(), u8(to).c_str()) == 0; }

void makeDir(const std::wstring& p) { mkdirs(u8(p)); }

long long fileSize(const std::wstring& p) {
    struct stat st;
    return stat(u8(p).c_str(), &st) == 0 ? (long long)st.st_size : -1;
}

static double mtimeOf(const struct stat& st) { return (double)st.st_mtim.tv_sec + st.st_mtim.tv_nsec / 1e9; }

double mtime(const std::wstring& p) {
    struct stat st;
    return stat(u8(p).c_str(), &st) == 0 ? mtimeOf(st) : 0;
}

void touch(const std::wstring& p) { utimensat(AT_FDCWD, u8(p).c_str(), nullptr, 0); }

std::vector<Entry> list(const std::wstring& dir, const std::wstring& suffix) {
    std::vector<Entry> out;
    std::string d = u8(dir), suf = u8(suffix);
    for (auto& c : suf) c = (char)tolower((unsigned char)c);
    DIR* dp = opendir(d.c_str());
    if (!dp) return out;
    while (dirent* e = readdir(dp)) {
        std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        std::string low = name;
        for (auto& c : low) c = (char)tolower((unsigned char)c);
        if (!suf.empty() && (low.size() < suf.size() || low.compare(low.size() - suf.size(), suf.size(), suf) != 0)) continue;
        struct stat st;
        if (stat((d + "/" + name).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        Entry en;
        en.name = widen(name);
        en.mtime = mtimeOf(st);
        en.size = (long long)st.st_size;
        out.push_back(en);
    }
    closedir(dp);
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
    return out;
}

FILE* open(const std::wstring& p, const char* mode) { return fopen(u8(p).c_str(), mode); }

unsigned pid() { return (unsigned)getpid(); }

bool processAlive(unsigned id) { return kill((pid_t)id, 0) == 0 || errno == EPERM; }

std::string localTime(double t) {
    time_t tt = (time_t)t;
    struct tm lt;
    localtime_r(&tt, &lt);
    char b[32];
    snprintf(b, sizeof(b), "%02d/%02d %02d:%02d", lt.tm_mday, lt.tm_mon + 1, lt.tm_hour, lt.tm_min);
    return b;
}

// ---------------------------------------------------------------- dialogs

static std::string shq(const std::string& s) {   // single-quote for the shell
    std::string o = "'";
    for (char c : s) { if (c == '\'') o += "'\\''"; else o += c; }
    return o + "'";
}

static bool have(const char* tool) {
    std::string cmd = std::string("command -v ") + tool + " >/dev/null 2>&1";
    return system(cmd.c_str()) == 0;
}

static std::string run(const std::string& cmd, int& status) {
    std::string out;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) { status = -1; return out; }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    status = pclose(p);
    return out;
}

bool fileDialog(void*, bool save, bool multi, const std::vector<Filter>& f, const wchar_t* defExt, const wchar_t* defName,
                std::vector<std::wstring>& out) {
    std::string cmd;
    if (have("zenity")) {
        cmd = "zenity --file-selection --title=Corte";
        if (save) cmd += " --save --confirm-overwrite";
        if (multi) cmd += " --multiple --separator='\n'";
        if (defName) cmd += " --filename=" + shq(u8(defName));
        for (auto& x : f) {
            std::string pat = u8(x.pattern);
            for (auto& c : pat) if (c == ';') c = ' ';
            cmd += " --file-filter=" + shq(u8(x.name) + " | " + pat);
        }
    } else if (have("kdialog")) {
        std::string filt;
        for (auto& x : f) {
            std::string pat = u8(x.pattern);
            for (auto& c : pat) if (c == ';') c = ' ';
            filt += (filt.empty() ? "" : "\n") + pat + "|" + u8(x.name);
        }
        std::string start = defName ? u8(defName) : ".";
        if (save) cmd = "kdialog --getsavefilename " + shq(start) + " " + shq(filt);
        else cmd = std::string("kdialog --getopenfilename ") + (multi ? "--multiple --separate-output " : "") + shq(start) + " " + shq(filt);
    } else {
        logf("dialogo de arquivo: instale o zenity (sudo apt install zenity)");
        return false;
    }
    int status = 0;
    std::string res = run(cmd + " 2>/dev/null", status);
    if (status != 0) return false;
    size_t s = 0;
    while (s < res.size()) {
        size_t e = res.find('\n', s);
        std::string line = res.substr(s, e == std::string::npos ? std::string::npos : e - s);
        if (!line.empty()) {
            if (save && defExt && line.find('.', line.find_last_of('/') + 1) == std::string::npos) line += "." + u8(defExt);
            out.push_back(widen(line));
        }
        if (e == std::string::npos) break;
        s = e + 1;
    }
    return !out.empty();
}

int ask(void* owner, const std::wstring& text, bool withCancel) {
    SDL_MessageBoxButtonData buttons[3] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Sim"},
        {0, 0, "Não"},
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, -1, "Cancelar"},
    };
    std::string msg = u8(text);
    SDL_MessageBoxData d{};
    d.flags = SDL_MESSAGEBOX_INFORMATION;
    d.window = (SDL_Window*)owner;
    d.title = "Corte";
    d.message = msg.c_str();
    d.numbuttons = withCancel ? 3 : 2;
    d.buttons = buttons;
    int id = withCancel ? -1 : 0;
    if (SDL_ShowMessageBox(&d, &id) != 0) return withCancel ? -1 : 0;
    return id;
}

void reveal(const std::wstring& path) {
    std::string p = u8(path);
    size_t k = p.find_last_of('/');
    std::string dir = k == std::string::npos ? "." : p.substr(0, k);
    std::string cmd = "xdg-open " + shq(dir) + " >/dev/null 2>&1 &";
    if (system(cmd.c_str()) != 0) logf("xdg-open falhou");
}

}  // namespace plat
