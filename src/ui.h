#pragma once
#include "gpu.h"

struct C4 { float r, g, b, a; };
inline C4 rgb(int hex, float a = 1) {
    return {((hex >> 16) & 255) / 255.f, ((hex >> 8) & 255) / 255.f, (hex & 255) / 255.f, a};
}

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    float r() const { return x + w; }
    float b() const { return y + h; }
    bool hit(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
    Rect pad(float p) const { return {x + p, y + p, w - 2 * p, h - 2 * p}; }
};

struct Input {
    float mx = 0, my = 0;
    bool down[3] = {}, pressed[3] = {}, released[3] = {};
    bool dbl = false;
    float wheel = 0;
    bool ctrl = false, shift = false, alt = false;
    std::vector<int> keys;            // VK codes pressed this frame
    std::vector<std::wstring> drops;  // files dropped on the window
    bool any = false;                 // anything happened this frame
    void endFrame() {
        for (int i = 0; i < 3; i++) pressed[i] = released[i] = false;
        dbl = false; wheel = 0; keys.clear(); drops.clear(); any = false;
    }
};

namespace theme {
const C4 bg = rgb(0x15161a), panel = rgb(0x1d1f25), panel2 = rgb(0x24272e), line = rgb(0x30343d);
const C4 text = rgb(0xe6e8ee), dim = rgb(0x8d93a1), accent = rgb(0xff5a3c), accent2 = rgb(0xffa23c);
const C4 btn = rgb(0x2c3039), btnHot = rgb(0x383d48), btnDown = rgb(0x454b58);
const C4 clipVideo = rgb(0x3a6fd8), clipAudio = rgb(0x2f9e6e), clipImage = rgb(0x8a55d0);
}

// Immediate-mode UI. Coordinates are logical pixels; Gpu::drawUI scales them to the window.
class UI {
public:
    Gpu* gpu = nullptr;
    Input* in = nullptr;
    float scale = 1;
    int screenW = 0, screenH = 0;   // logical
    std::vector<UIVert> v;
    std::vector<DrawCmd> cmds;
    uint64_t hot = 0, active = 0;
    Cursor cursor = Cursor::Arrow;

    void begin(Gpu& g, Input& input, int logicalW, int logicalH, float uiScale);
    void end();
    void pushClip(Rect r);
    void popClip();

    void rect(Rect r, C4 c);
    void frame(Rect r, C4 c, float th = 1);
    void line(float x0, float y0, float x1, float y1, float th, C4 c);
    void tri(float x0, float y0, float x1, float y1, float x2, float y2, C4 c);
    void image(GpuView* srv, Rect r, C4 tint = {1, 1, 1, 1}, float u0 = 0, float v0 = 0, float u1 = 1, float v1 = 1);
    float textW(const char* s, bool big = false) const;
    float lineH(bool big = false) const;
    void text(const char* s, float x, float y, C4 c, int align = 0, bool big = false);
    // text vertically centered in r, clipped with "..." if too long
    void label(const char* s, Rect r, C4 c, int align = 0, bool big = false);

    bool hovered(Rect r) const { return r.hit(in->mx, in->my); }
    uint64_t idOf(const char* label, const void* extra = nullptr) const;
    bool button(const char* label, Rect r, bool enabled = true, bool toggled = false, const void* idExtra = nullptr);
    // Returns true while the value changes. *started is set on the frame the drag begins (for undo).
    bool slider(const char* label, Rect r, float& val, float mn, float mx, const char* fmt, float def, bool* started = nullptr);

private:
    std::vector<ClipRect> clips;
    void addQuad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, C4 c, float mode,
                 GpuView* img);
    void need(GpuView* img);
    std::string ellipsize(const char* s, float maxW, bool big) const;
};
