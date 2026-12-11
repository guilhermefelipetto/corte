#include "../editor.h"
#include <shellapi.h>
#include <objbase.h>

static Gpu gGpu;
static Editor gEd;
static Input gIn;
static float gScale = 1;
static bool gResized = false, gMinimized = false;

static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto setMouse = [&] {
        gIn.mx = (float)(short)LOWORD(lp) / gScale;
        gIn.my = (float)(short)HIWORD(lp) / gScale;
        gIn.any = true;
    };
    switch (msg) {
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: {
        int b = (msg == WM_RBUTTONDOWN) ? 1 : (msg == WM_MBUTTONDOWN ? 2 : 0);
        setMouse();
        gIn.down[b] = gIn.pressed[b] = true;
        if (msg == WM_LBUTTONDBLCLK) gIn.dbl = true;
        SetCapture(h);
        return 0;
    }
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: {
        int b = (msg == WM_RBUTTONUP) ? 1 : (msg == WM_MBUTTONUP ? 2 : 0);
        setMouse();
        gIn.down[b] = false;
        gIn.released[b] = true;
        if (!gIn.down[0] && !gIn.down[1] && !gIn.down[2]) ReleaseCapture();
        return 0;
    }
    case WM_MOUSEMOVE: setMouse(); return 0;
    case WM_MOUSEWHEEL: gIn.wheel += (float)GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA; gIn.any = true; return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        gIn.keys.push_back((int)wp);
        gIn.any = true;
        if (msg == WM_SYSKEYDOWN && wp == VK_F4) break;
        return 0;
    case WM_DROPFILES: {
        HDROP d = (HDROP)wp;
        UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; i++) {
            wchar_t buf[MAX_PATH * 2];
            if (DragQueryFileW(d, i, buf, MAX_PATH * 2)) gIn.drops.push_back(buf);
        }
        DragFinish(d);
        gIn.any = true;
        SetForegroundWindow(h);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            LPCWSTR c = IDC_ARROW;
            switch (gEd.ui.cursor) {
            case Cursor::SizeWE: c = IDC_SIZEWE; break;
            case Cursor::SizeAll: c = IDC_SIZEALL; break;
            case Cursor::Hand: c = IDC_HAND; break;
            default: break;
            }
            SetCursor(LoadCursorW(nullptr, c));
            return TRUE;
        }
        break;
    case WM_SIZE:
        gMinimized = wp == SIZE_MINIMIZED;
        gResized = true;
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize = {(LONG)(1000 * gScale), (LONG)(640 * gScale)};
        return 0;
    }
    case WM_DPICHANGED: {
        gScale = HIWORD(wp) / 96.f;
        gGpu.rebuildFonts(gScale);
        RECT* r = (RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_CLOSE:
        if (gEd.confirmClose()) DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int selftest(const std::wstring& mediaDir, const std::wstring& outDir);
int bench(const std::wstring& video, const std::wstring& outDir, bool exportOnly);
int benchAudio(const std::wstring& file, const std::wstring& outDir);

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (argc >= 4 && wcscmp(argv[1], L"--selftest") == 0) {
        int r = selftest(argv[2], argv[3]);
        CoUninitialize();
        return r;
    }
    if (argc >= 5 && wcscmp(argv[1], L"--bench") == 0 && wcscmp(argv[4], L"audio") == 0) {
        int r = benchAudio(argv[2], argv[3]);
        CoUninitialize();
        return r;
    }
    if (argc >= 4 && wcscmp(argv[1], L"--bench") == 0) {
        int r = bench(argv[2], argv[3], argc >= 5 && wcscmp(argv[4], L"export") == 0);
        CoUninitialize();
        return r;
    }
    logInit(exeDir() + L"\\corte.log");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"CorteWnd";
    wc.hbrBackground = CreateSolidBrush(RGB(21, 22, 26));
    RegisterClassExW(&wc);

    HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    UINT dpiX = 96, dpiY = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE sh = LoadLibraryW(L"shcore.dll"))
        if (auto f = (GetDpiForMonitorFn)GetProcAddress(sh, "GetDpiForMonitor")) f(mon, 0, &dpiX, &dpiY);
    gScale = dpiX / 96.f;
    int ww = mi.rcWork.right - mi.rcWork.left, wh = mi.rcWork.bottom - mi.rcWork.top;
    int w = std::min(ww - 40, (int)(1600 * gScale)), h = std::min(wh - 40, (int)(940 * gScale));
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Corte", WS_OVERLAPPEDWINDOW, mi.rcWork.left + (ww - w) / 2,
                                mi.rcWork.top + (wh - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;
    gScale = GetDpiForWindow(hwnd) / 96.f;
    DragAcceptFiles(hwnd, TRUE);

    std::string err;
    if (!gGpu.init(hwnd, gScale, err) || !gEd.init(gGpu, hwnd, err)) {
        MessageBoxW(hwnd, widen("Falha ao iniciar: " + err).c_str(), L"Corte", MB_ICONERROR);
        return 1;
    }
    logf("GPU: %s", gGpu.adapterName.c_str());
    ShowWindow(hwnd, show == SW_SHOWMINIMIZED ? SW_SHOWNORMAL : show);

    // files passed on the command line (e.g. "Abrir com" / drag onto the exe)
    std::vector<std::wstring> files;
    for (int i = 1; i < argc; i++) files.push_back(argv[i]);
    if (!files.empty()) gIn.drops = files;
    else gEd.recoverAutosave();   // crashed last time? offer the autosave

    std::wstring lastTitle;
    bool running = true;
    while (running) {
        if (!gEd.busy() && !gIn.any && !gResized)
            MsgWaitForMultipleObjects(0, nullptr, FALSE, gMinimized ? INFINITE : 250, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) { running = false; break; }
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        if (!running) break;
        if (gMinimized) continue;
        if (gResized) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            gGpu.resize(rc.right, rc.bottom);
            gResized = false;
        }
        gIn.ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        gIn.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        gIn.alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        gEd.frame(gIn, nullptr, gGpu.backW, gGpu.backH, gScale);
        gGpu.present(true);
        gIn.endFrame();
        std::wstring t = gEd.title();
        if (t != lastTitle) { SetWindowTextW(hwnd, t.c_str()); lastTitle = t; }
    }
    gEd.shutdown();
    CoUninitialize();
    return 0;
}
