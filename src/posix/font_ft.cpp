// UI font rasterizer on Linux: FreeType, with the system's sans-serif (fontconfig's pick, else common paths).
#include "../gpu.h"
#include <ft2build.h>
#include FT_FREETYPE_H

static std::string fcMatch(const char* pattern) {
    std::string cmd = std::string("fc-match -f '%{file}' '") + pattern + "' 2>/dev/null";
    std::string out;
    if (FILE* p = popen(cmd.c_str(), "r")) {
        char buf[1024];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
        pclose(p);
    }
    return out;
}

static std::string findFont(bool bold) {
    std::string f = fcMatch(bold ? "sans-serif:weight=semibold" : "sans-serif:weight=regular");
    if (!f.empty() && plat::exists(widen(f))) return f;
    static const char* regular[] = {"/usr/share/fonts/truetype/ubuntu/Ubuntu-R.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                                    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                                    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"};
    static const char* semibold[] = {"/usr/share/fonts/truetype/ubuntu/Ubuntu-M.ttf", "/usr/share/fonts/truetype/noto/NotoSans-SemiBold.ttf",
                                     "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                                     "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"};
    for (const char* p : bold ? semibold : regular)
        if (plat::exists(widen(p))) return p;
    return {};
}

bool rasterizeFonts(float uiScale, Font& fontS, Font& fontL, std::vector<uint8_t>& a, int W, int H) {
    FT_Library lib;
    if (FT_Init_FreeType(&lib)) return false;
    a.assign((size_t)W * H, 0);
    int x = 2, y = 2;
    bool ok = true;
    auto build = [&](Font& f, float px, bool bold) {
        std::string file = findFont(bold);
        if (file.empty()) file = findFont(false);
        FT_Face face;
        if (file.empty() || FT_New_Face(lib, file.c_str(), 0, &face)) { logf("fonte nao encontrada"); ok = false; return; }
        FT_Set_Pixel_Sizes(face, 0, (FT_UInt)std::lround(px * uiScale));
        int asc = (int)(face->size->metrics.ascender >> 6), desc = (int)(-face->size->metrics.descender >> 6);
        int lh = asc + desc;
        f.lineH = (float)lh;
        f.scale = uiScale;
        f.g.assign(256, Glyph{});
        if (x > 2) { x = 2; y += lh + 4; }
        for (int cp = 32; cp < 256; cp++) {
            if (cp >= 127 && cp < 160) continue;
            if (FT_Load_Char(face, (FT_ULong)cp, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT)) continue;
            FT_GlyphSlot gs = face->glyph;
            int adv = (int)(gs->advance.x >> 6);
            int gw = adv + 6;
            if (x + gw >= W - 8) { x = 2; y += lh + 4; }
            if (y + lh >= H - 8) break;
            const FT_Bitmap& bm = gs->bitmap;
            for (unsigned r = 0; r < bm.rows; r++)
                for (unsigned c = 0; c < bm.width; c++) {
                    int dx = x + 3 + gs->bitmap_left + (int)c, dy = y + asc - gs->bitmap_top + (int)r;
                    if (dx < 0 || dy < 0 || dx >= W || dy >= H) continue;
                    uint8_t v = bm.buffer[r * bm.pitch + c];
                    a[(size_t)dy * W + dx] = std::max(a[(size_t)dy * W + dx], v);
                }
            Glyph g;
            g.u0 = x / (float)W; g.v0 = y / (float)H;
            g.u1 = (x + gw) / (float)W; g.v1 = (y + lh) / (float)H;
            g.w = (float)gw; g.adv = (float)adv;
            f.g[cp] = g;
            x += gw + 2;
        }
        y += lh + 4;
        x = 2;
        FT_Done_Face(face);
    };
    build(fontS, 14.f, false);
    build(fontL, 20.f, true);
    FT_Done_FreeType(lib);
    return ok;
}
