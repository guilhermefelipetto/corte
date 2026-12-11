#include "ui.h"

static unsigned utf8Next(const char*& s) {
    unsigned char c = (unsigned char)*s++;
    if (c < 0x80) return c;
    if ((c >> 5) == 6 && *s) return ((c & 0x1F) << 6) | ((unsigned char)*s++ & 0x3F);
    if ((c >> 4) == 14 && s[0] && s[1]) {
        unsigned a = (unsigned char)*s++, b = (unsigned char)*s++;
        return ((c & 0x0F) << 12) | ((a & 0x3F) << 6) | (b & 0x3F);
    }
    while (*s && ((unsigned char)*s & 0xC0) == 0x80) s++;
    return '?';
}

void UI::begin(Gpu& g, Input& input, int w, int h, float s) {
    gpu = &g; in = &input; screenW = w; screenH = h; scale = s;
    v.clear(); cmds.clear(); clips.clear();
    hot = 0;
    cursor = Cursor::Arrow;
    clips.push_back({0, 0, (int)std::ceil(w * s), (int)std::ceil(h * s)});
}

void UI::end() {
    if (!in->down[0]) active = 0;
}

void UI::pushClip(Rect r) {
    ClipRect c{(int)std::floor(r.x * scale), (int)std::floor(r.y * scale), (int)std::ceil(r.r() * scale),
               (int)std::ceil(r.b() * scale)};
    const ClipRect& p = clips.back();
    c.l = std::max(c.l, p.l); c.t = std::max(c.t, p.t);
    c.r = std::min(c.r, p.r); c.b = std::min(c.b, p.b);
    clips.push_back(c);
}

void UI::popClip() { if (clips.size() > 1) clips.pop_back(); }

void UI::need(GpuView* img) {
    const ClipRect& c = clips.back();
    if (!cmds.empty()) {
        DrawCmd& last = cmds.back();
        bool sameClip = memcmp(&last.clip, &c, sizeof(c)) == 0;
        if (sameClip && (img == nullptr || last.img == img || last.img == nullptr)) {
            if (img) last.img = img;
            return;
        }
    }
    cmds.push_back({(uint32_t)v.size(), 0, img, c});
}

void UI::addQuad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, C4 c, float mode,
                 GpuView* img) {
    need(img);
    UIVert a{x0, y0, u0, v0, c.r, c.g, c.b, c.a, mode}, b{x1, y0, u1, v0, c.r, c.g, c.b, c.a, mode};
    UIVert d{x1, y1, u1, v1, c.r, c.g, c.b, c.a, mode}, e{x0, y1, u0, v1, c.r, c.g, c.b, c.a, mode};
    v.insert(v.end(), {a, b, d, a, d, e});
    cmds.back().count += 6;
}

void UI::rect(Rect r, C4 c) {
    if (r.w <= 0 || r.h <= 0) return;
    addQuad(r.x, r.y, r.r(), r.b(), gpu->whiteU, gpu->whiteV, gpu->whiteU, gpu->whiteV, c, 0, nullptr);
}

void UI::frame(Rect r, C4 c, float th) {
    rect({r.x, r.y, r.w, th}, c);
    rect({r.x, r.b() - th, r.w, th}, c);
    rect({r.x, r.y + th, th, r.h - 2 * th}, c);
    rect({r.r() - th, r.y + th, th, r.h - 2 * th}, c);
}

void UI::line(float x0, float y0, float x1, float y1, float th, C4 c) {
    float dx = x1 - x0, dy = y1 - y0, l = std::sqrt(dx * dx + dy * dy);
    if (l < 1e-4f) return;
    float nx = -dy / l * th * 0.5f, ny = dx / l * th * 0.5f;
    need(nullptr);
    float u = gpu->whiteU, w = gpu->whiteV;
    UIVert a{x0 + nx, y0 + ny, u, w, c.r, c.g, c.b, c.a, 0}, b{x1 + nx, y1 + ny, u, w, c.r, c.g, c.b, c.a, 0};
    UIVert d{x1 - nx, y1 - ny, u, w, c.r, c.g, c.b, c.a, 0}, e{x0 - nx, y0 - ny, u, w, c.r, c.g, c.b, c.a, 0};
    v.insert(v.end(), {a, b, d, a, d, e});
    cmds.back().count += 6;
}

void UI::tri(float x0, float y0, float x1, float y1, float x2, float y2, C4 c) {
    need(nullptr);
    float u = gpu->whiteU, w = gpu->whiteV;
    v.push_back({x0, y0, u, w, c.r, c.g, c.b, c.a, 0});
    v.push_back({x1, y1, u, w, c.r, c.g, c.b, c.a, 0});
    v.push_back({x2, y2, u, w, c.r, c.g, c.b, c.a, 0});
    cmds.back().count += 3;
}

void UI::image(GpuView* srv, Rect r, C4 tint, float u0, float v0, float u1, float v1) {
    if (!srv || r.w <= 0 || r.h <= 0) return;
    addQuad(r.x, r.y, r.r(), r.b(), u0, v0, u1, v1, tint, 1, srv);
}

float UI::textW(const char* s, bool big) const {
    const Font& f = big ? gpu->fontL : gpu->fontS;
    float w = 0;
    while (*s) w += f.get(utf8Next(s)).adv;
    return w / f.scale;
}

float UI::lineH(bool big) const {
    const Font& f = big ? gpu->fontL : gpu->fontS;
    return f.lineH / f.scale;
}

void UI::text(const char* s, float x, float y, C4 c, int align, bool big) {
    const Font& f = big ? gpu->fontL : gpu->fontS;
    float tw = textW(s, big);
    if (align == 1) x -= tw * 0.5f;
    else if (align == 2) x -= tw;
    // snap to physical pixels so the 1:1 atlas stays crisp
    float px = std::round(x * scale), py = std::round(y * scale);
    float lh = f.lineH;
    while (*s) {
        const Glyph& g = f.get(utf8Next(s));
        float gx = px - 3;
        addQuad(gx / scale, py / scale, (gx + g.w) / scale, (py + lh) / scale, g.u0, g.v0, g.u1, g.v1, c, 0, nullptr);
        px += g.adv;
    }
}

std::string UI::ellipsize(const char* s, float maxW, bool big) const {
    if (textW(s, big) <= maxW) return s;
    std::string out = s;
    while (!out.empty()) {
        // drop one UTF-8 code point
        size_t k = out.size() - 1;
        while (k > 0 && ((unsigned char)out[k] & 0xC0) == 0x80) k--;
        out.erase(k);
        if (textW((out + "...").c_str(), big) <= maxW) return out + "...";
    }
    return "";
}

void UI::label(const char* s, Rect r, C4 c, int align, bool big) {
    std::string t = ellipsize(s, r.w, big);
    float x = align == 1 ? r.x + r.w / 2 : (align == 2 ? r.r() : r.x);
    text(t.c_str(), x, r.y + (r.h - lineH(big)) / 2, c, align, big);
}

uint64_t UI::idOf(const char* label, const void* extra) const {
    uint64_t h = 1469598103934665603ull ^ (uint64_t)(uintptr_t)extra;
    for (const char* p = label; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    return h;
}

bool UI::button(const char* label_, Rect r, bool enabled, bool toggled, const void* idExtra) {
    uint64_t id = idOf(label_, idExtra);
    bool over = enabled && hovered(r);
    if (over) hot = id;
    if (over && in->pressed[0]) active = id;
    bool clicked = over && in->released[0] && active == id;
    C4 bgc = !enabled ? theme::panel2 : (active == id && in->down[0] ? theme::btnDown : (over ? theme::btnHot : theme::btn));
    if (toggled) bgc = over ? rgb(0xff7356) : theme::accent;
    rect(r, bgc);
    label(label_, r.pad(6), enabled ? (toggled ? rgb(0x101010) : theme::text) : theme::dim, 1);
    return clicked;
}

bool UI::slider(const char* label_, Rect r, float& val, float mn, float mx, const char* fmt, float def, bool* started) {
    uint64_t id = idOf(label_, &val);
    float labelW = r.w * 0.38f;
    Rect track{r.x + labelW, r.y + r.h / 2 - 3, r.w - labelW - 54, 6};
    Rect hit{track.x - 6, r.y, track.w + 12, r.h};
    label(label_, {r.x, r.y, labelW - 6, r.h}, theme::dim);
    bool over = hovered(hit);
    if (over) hot = id;
    bool changed = false;
    if (over && in->pressed[0]) {
        active = id;
        if (started) *started = true;
        if (in->dbl) { val = def; changed = true; active = 0; }
    }
    if (active == id && in->down[0]) {
        float f = clampv((in->mx - track.x) / track.w, 0.f, 1.f);
        float nv = mn + f * (mx - mn);
        if (nv != val) { val = nv; changed = true; }
    }
    float f = clampv((val - mn) / (mx - mn), 0.f, 1.f);
    rect(track, theme::panel2);
    float z = clampv((0 - mn) / (mx - mn), 0.f, 1.f);   // fill from zero when the range crosses it
    float fa = mn < 0 ? z : 0;
    rect({track.x + track.w * std::min(fa, f), track.y, track.w * std::fabs(f - fa), track.h},
         active == id ? theme::accent2 : theme::accent);
    float kx = track.x + track.w * f;
    rect({kx - 4, r.y + r.h / 2 - 8, 8, 16}, over || active == id ? rgb(0xffffff) : rgb(0xd0d4dc));
    char buf[64];
    snprintf(buf, sizeof(buf), fmt, val);
    label(buf, {track.r() + 8, r.y, 46, r.h}, theme::text, 2);
    if (over || active == id) cursor = Cursor::SizeWE;
    return changed;
}
