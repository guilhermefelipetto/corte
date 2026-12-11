// UI font rasterizer on Windows: GDI, Segoe UI. Used by both the D3D11 and the GL build on Windows.
#include "../gpu.h"

bool rasterizeFonts(float uiScale, Font& fontS, Font& fontL, std::vector<uint8_t>& a, int W, int H) {
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return false; }
    HGDIOBJ oldB = SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    int x = 2, y = 2;
    auto build = [&](Font& f, float px, int weight) {
        HFONT font = CreateFontW(-(int)std::lround(px * uiScale), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS,
                                 L"Segoe UI");
        HGDIOBJ oldF = SelectObject(dc, font);
        TEXTMETRICW tm;
        GetTextMetricsW(dc, &tm);
        f.lineH = (float)tm.tmHeight;
        f.scale = uiScale;
        f.g.assign(256, Glyph{});
        if (x > 2) { x = 2; y += tm.tmHeight + 4; }
        for (int cp = 32; cp < 256; cp++) {
            if (cp >= 127 && cp < 160) continue;
            wchar_t ch = (wchar_t)cp;
            SIZE sz;
            GetTextExtentPoint32W(dc, &ch, 1, &sz);
            int gw = sz.cx + 6;
            if (x + gw >= W - 8) { x = 2; y += tm.tmHeight + 4; }
            TextOutW(dc, x + 3, y, &ch, 1);
            Glyph g;
            g.u0 = x / (float)W; g.v0 = y / (float)H;
            g.u1 = (x + gw) / (float)W; g.v1 = (y + tm.tmHeight) / (float)H;
            g.w = (float)gw; g.adv = (float)sz.cx;
            f.g[cp] = g;
            x += gw + 2;
        }
        y += tm.tmHeight + 4;
        x = 2;
        SelectObject(dc, oldF);
        DeleteObject(font);
    };
    build(fontS, 14.f, FW_NORMAL);
    build(fontL, 20.f, FW_SEMIBOLD);
    GdiFlush();
    a.assign((size_t)W * H, 0);
    const uint8_t* p = (const uint8_t*)bits;
    for (size_t i = 0; i < a.size(); i++) a[i] = p[i * 4 + 2];
    SelectObject(dc, oldB);
    DeleteObject(bmp);
    DeleteDC(dc);
    return true;
}
