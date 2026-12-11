// Platform services on Windows (files, dialogs, processes).
#include "../common.h"
#include <shobjidl.h>
#include <shellapi.h>
#include <shlobj.h>

namespace plat {

static double fileTimeToUnix(const FILETIME& ft) {
    ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}};
    return (double)u.QuadPart / 1e7 - 11644473600.0;
}

std::wstring appDataDir() {
    static std::wstring dir;
    if (!dir.empty()) return dir;
    PWSTR la = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &la))) {
        dir = std::wstring(la) + L"\\Corte";
        CoTaskMemFree(la);
    } else {
        dir = tempDir() + L"Corte";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring tempDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, buf);
    return n ? std::wstring(buf, n) : L".\\";
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool isDir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool removeFile(const std::wstring& p) { return DeleteFileW(p.c_str()) != 0; }

bool renameReplace(const std::wstring& from, const std::wstring& to) {
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

void makeDir(const std::wstring& p) { CreateDirectoryW(p.c_str(), nullptr); }

long long fileSize(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return -1;
    return (long long)(((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow);
}

double mtime(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return fileTimeToUnix(fa.ftLastWriteTime);
}

void touch(const std::wstring& p) {
    HANDLE f = CreateFileW(p.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    SetFileTime(f, nullptr, nullptr, &now);
    CloseHandle(f);
}

std::vector<Entry> list(const std::wstring& dir, const std::wstring& suffix) {
    std::vector<Entry> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*" + suffix).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        Entry e;
        e.name = fd.cFileName;
        e.mtime = fileTimeToUnix(fd.ftLastWriteTime);
        e.size = (long long)(((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
        out.push_back(e);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

FILE* open(const std::wstring& p, const char* mode) { return _wfopen(p.c_str(), widen(mode).c_str()); }

unsigned pid() { return (unsigned)GetCurrentProcessId(); }

bool processAlive(unsigned id) {
    HANDLE ph = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)id);
    if (!ph) return false;
    bool alive = WaitForSingleObject(ph, 0) == WAIT_TIMEOUT;
    CloseHandle(ph);
    return alive;
}

std::string localTime(double t) {
    ULARGE_INTEGER u;
    u.QuadPart = (unsigned long long)((t + 11644473600.0) * 1e7);
    FILETIME ft{u.LowPart, u.HighPart}, lt;
    SYSTEMTIME st;
    FileTimeToLocalFileTime(&ft, &lt);
    FileTimeToSystemTime(&lt, &st);
    char b[32];
    snprintf(b, sizeof(b), "%02d/%02d %02d:%02d", st.wDay, st.wMonth, st.wHour, st.wMinute);
    return b;
}

bool fileDialog(void* owner, bool save, bool multi, const std::vector<Filter>& f, const wchar_t* defExt,
                const wchar_t* defName, std::vector<std::wstring>& out) {
    if (!owner) return false;
    ComPtr<IFileDialog> dlg;
    if (FAILED(CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dlg))))
        return false;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    opts |= FOS_FORCEFILESYSTEM;
    if (multi) opts |= FOS_ALLOWMULTISELECT;
    if (save) opts |= FOS_OVERWRITEPROMPT;
    dlg->SetOptions(opts);
    std::vector<COMDLG_FILTERSPEC> spec;
    for (auto& x : f) spec.push_back({x.name.c_str(), x.pattern.c_str()});
    dlg->SetFileTypes((UINT)spec.size(), spec.data());
    if (defExt) dlg->SetDefaultExtension(defExt);
    if (defName) dlg->SetFileName(defName);
    if (dlg->Show((HWND)owner) != S_OK) return false;
    if (!save && multi) {
        ComPtr<IFileOpenDialog> od;
        if (FAILED(dlg.As(&od))) return false;
        ComPtr<IShellItemArray> items;
        if (FAILED(od->GetResults(&items))) return false;
        DWORD n = 0;
        items->GetCount(&n);
        for (DWORD i = 0; i < n; i++) {
            ComPtr<IShellItem> it;
            items->GetItemAt(i, &it);
            PWSTR p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { out.push_back(p); CoTaskMemFree(p); }
        }
    } else {
        ComPtr<IShellItem> it;
        if (FAILED(dlg->GetResult(&it))) return false;
        PWSTR p = nullptr;
        if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { out.push_back(p); CoTaskMemFree(p); }
    }
    return !out.empty();
}

int ask(void* owner, const std::wstring& text, bool withCancel) {
    int r = MessageBoxW((HWND)owner, text.c_str(), L"Corte", (withCancel ? MB_YESNOCANCEL : MB_YESNO) | MB_ICONQUESTION);
    return r == IDYES ? 1 : (r == IDNO ? 0 : -1);
}

void reveal(const std::wstring& path) {
    std::wstring args = L"/select,\"" + path + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

}  // namespace plat
