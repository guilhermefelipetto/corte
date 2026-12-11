// Entry point of the GL build (Linux; also builds on Windows for testing): SDL2 window, input, main loop.
#include "../editor.h"
#include "gl.h"
#ifdef _WIN32
#include <SDL_syswm.h>   // (on Linux it drags in X11, whose Font/Cursor types clash with ours)
#endif

int selftest(const std::wstring& mediaDir, const std::wstring& outDir);
int bench(const std::wstring& video, const std::wstring& outDir, bool exportOnly);
int benchAudio(const std::wstring& file, const std::wstring& outDir);

static int vkFromSDL(SDL_Keycode k) {
    if (k >= SDLK_a && k <= SDLK_z) return 'A' + (k - SDLK_a);
    if (k >= SDLK_0 && k <= SDLK_9) return '0' + (k - SDLK_0);
    switch (k) {
    case SDLK_SPACE: return VK_SPACE;
    case SDLK_BACKSPACE: return VK_BACK;
    case SDLK_DELETE: return VK_DELETE;
    case SDLK_LEFT: return VK_LEFT;
    case SDLK_RIGHT: return VK_RIGHT;
    case SDLK_UP: return VK_UP;
    case SDLK_DOWN: return VK_DOWN;
    case SDLK_HOME: return VK_HOME;
    case SDLK_END: return VK_END;
    case SDLK_ESCAPE: return VK_ESCAPE;
    case SDLK_RETURN: return VK_RETURN;
    case SDLK_TAB: return VK_TAB;
    case SDLK_PLUS: case SDLK_EQUALS: return VK_OEM_PLUS;
    case SDLK_MINUS: return VK_OEM_MINUS;
    case SDLK_KP_PLUS: return VK_ADD;
    case SDLK_KP_MINUS: return VK_SUBTRACT;
    case SDLK_F4: return VK_F4;
    default: return 0;
    }
}

int main(int argc, char** argv) {
    SDL_SetMainReady();
    std::vector<std::wstring> args;
    for (int i = 1; i < argc; i++) args.push_back(widen(argv[i]));
    if (args.size() >= 3 && args[0] == L"--selftest") return selftest(args[1], args[2]);
    if (args.size() >= 4 && args[0] == L"--bench" && args[3] == L"audio") return benchAudio(args[1], args[2]);
    if (args.size() >= 3 && args[0] == L"--bench") return bench(args[1], args[2], args.size() >= 4 && args[3] == L"export");

    logInit(plat::appDataDir() + plat::kSep + L"corte.log");
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 1;
    }
    // UI scale from the monitor's DPI (96 = 100%)
    float ddpi = 96;
    if (SDL_GetDisplayDPI(0, &ddpi, nullptr, nullptr) != 0 || ddpi <= 0) ddpi = 96;
    float scale = clampv(std::round(ddpi / 96.f * 4) / 4, 1.f, 3.f);
    SDL_Rect usable{0, 0, 1600, 940};
    SDL_GetDisplayUsableBounds(0, &usable);
    int w = std::min(usable.w - 40, (int)(1600 * scale)), h = std::min(usable.h - 40, (int)(940 * scale));
    SDL_Window* win = SDL_CreateWindow("Corte", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h,
                                       SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) { fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError()); return 1; }
    SDL_SetWindowMinimumSize(win, 900, 600);

    Gpu gpu;
    auto ed = std::make_unique<Editor>();
    std::string err;
    void* owner = win;   // dialogs' parent: the native window on Windows, the SDL window elsewhere
#ifdef _WIN32
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (SDL_GetWindowWMInfo(win, &wm)) owner = wm.info.win.window;
#endif
    if (!gpu.init(win, scale, err) || !ed->init(gpu, (HWND)owner, err)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Corte", ("Falha ao iniciar: " + err).c_str(), win);
        return 1;
    }
    logf("GPU: %s", gpu.adapterName.c_str());

    std::vector<std::wstring> files(args.begin(), args.end());
    Input in;
    if (!files.empty()) in.drops = files;
    else ed->recoverAutosave();

    SDL_Cursor* cursors[4] = {SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_ARROW), SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_SIZEWE),
                              SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_SIZEALL), SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_HAND)};
    Cursor lastCursor = Cursor::Arrow;
    std::wstring lastTitle;
    bool running = true;
    int buttonsDown = 0;
    while (running) {
        SDL_Event e;
        bool got = false;
        if (!ed->busy() && !in.any) got = SDL_WaitEventTimeout(&e, 250) != 0;
        else got = SDL_PollEvent(&e) != 0;
        while (got) {
            int ww = 1, wh = 1, dw = 1, dh = 1;
            SDL_GetWindowSize(win, &ww, &wh);
            SDL_GL_GetDrawableSize(win, &dw, &dh);
            float px = (float)dw / std::max(1, ww);   // window coords -> drawable pixels (HiDPI)
            auto setMouse = [&](int x, int y) { in.mx = x * px / scale; in.my = y * px / scale; in.any = true; };
            switch (e.type) {
            case SDL_QUIT:
                if (ed->confirmClose()) running = false;
                break;
            case SDL_MOUSEMOTION: setMouse(e.motion.x, e.motion.y); break;
            case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: {
                int b = e.button.button == SDL_BUTTON_RIGHT ? 1 : (e.button.button == SDL_BUTTON_MIDDLE ? 2 : 0);
                setMouse(e.button.x, e.button.y);
                if (e.type == SDL_MOUSEBUTTONDOWN) {
                    in.down[b] = in.pressed[b] = true;
                    if (b == 0 && e.button.clicks == 2) in.dbl = true;
                    if (buttonsDown++ == 0) SDL_CaptureMouse(SDL_TRUE);
                } else {
                    in.down[b] = false;
                    in.released[b] = true;
                    if (--buttonsDown <= 0) { buttonsDown = 0; SDL_CaptureMouse(SDL_FALSE); }
                }
                break;
            }
            case SDL_MOUSEWHEEL:
                in.wheel += e.wheel.preciseY != 0 ? e.wheel.preciseY : (float)e.wheel.y;
                in.any = true;
                break;
            case SDL_KEYDOWN:
                if (int vk = vkFromSDL(e.key.keysym.sym)) { in.keys.push_back(vk); in.any = true; }
                break;
            case SDL_DROPFILE:
                if (e.drop.file) { in.drops.push_back(widen(e.drop.file)); SDL_free(e.drop.file); in.any = true; }
                break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_EXPOSED) {
                    gpu.resize(dw, dh);
                    in.any = true;
                }
                break;
            default: break;
            }
            got = SDL_PollEvent(&e) != 0;
        }
        if (!running) break;
        if (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) continue;
        SDL_Keymod mod = SDL_GetModState();
        in.ctrl = (mod & KMOD_CTRL) != 0;
        in.shift = (mod & KMOD_SHIFT) != 0;
        in.alt = (mod & KMOD_ALT) != 0;
        int dw = 1, dh = 1;
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        gpu.resize(dw, dh);
        ed->frame(in, nullptr, dw, dh, scale);
        gpu.present(true);
        in.endFrame();
        if (ed->ui.cursor != lastCursor) {
            lastCursor = ed->ui.cursor;
            SDL_SetCursor(cursors[(int)lastCursor]);
        }
        std::wstring t = ed->title();
        if (t != lastTitle) { SDL_SetWindowTitle(win, narrow(t).c_str()); lastTitle = t; }
    }
    ed->shutdown();
    ed.reset();
    gpu.shutdown();
    for (auto* c : cursors) SDL_FreeCursor(c);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
