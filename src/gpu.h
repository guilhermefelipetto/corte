#pragma once
#include "common.h"

enum class PixFmt { BGRA8, R8, RG8 };
enum class Cursor { Arrow, SizeWE, SizeAll, Hand };

// Something a shader can sample (video plane, image, render target, thumbnail).
#ifdef CORTE_D3D11
using GpuView = ID3D11ShaderResourceView;
using ViewRef = ComPtr<ID3D11ShaderResourceView>;
inline GpuView* raw(const ViewRef& v) { return v.Get(); }
#else
struct GpuView {
    unsigned tex = 0;   // GL texture name
    int w = 0, h = 0;
    PixFmt fmt = PixFmt::BGRA8;
    ~GpuView();
};
using ViewRef = std::shared_ptr<GpuView>;
inline GpuView* raw(const ViewRef& v) { return v.get(); }
#endif

struct Glyph { float u0 = 0, v0 = 0, u1 = 0, v1 = 0, w = 0, adv = 0; };

// Glyph metrics are in atlas pixels; `scale` = atlas pixels per logical UI pixel.
struct Font {
    std::vector<Glyph> g;
    float lineH = 0, scale = 1;
    const Glyph& get(unsigned cp) const { return (cp < g.size() && g[cp].adv > 0) ? g[cp] : g['?']; }
};

// Rasterizes the two UI fonts (14 px regular, 20 px semibold; Latin-1 so pt-BR accents work) into one
// 8-bit atlas of W x H. Platform: GDI (font_gdi.cpp) or FreeType (font_ft.cpp).
bool rasterizeFonts(float uiScale, Font& fontSmall, Font& fontLarge, std::vector<uint8_t>& atlas, int W, int H);

struct UIVert { float x, y, u, v, r, g, b, a, mode; };
struct ClipRect { int l = 0, t = 0, r = 0, b = 0; };
struct DrawCmd { uint32_t first, count; GpuView* img; ClipRect clip; };

class Gpu;

struct RenderTarget {
    ViewRef view;   // sample it
    int w = 0, h = 0;
    PixFmt fmt = PixFmt::BGRA8;
#ifdef CORTE_D3D11
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
#else
    unsigned fbo = 0;
    RenderTarget() = default;
    RenderTarget(const RenderTarget&) = delete;
    RenderTarget& operator=(const RenderTarget&) = delete;
    ~RenderTarget();
#endif
    bool ensure(Gpu& g, int w, int h, PixFmt f = PixFmt::BGRA8);
    bool valid() const { return w > 0 && view; }
};

// Effects: effects/*.hlsl. Each defines `float3 effect(float3 c, float2 uv)` and is compiled into its own copy
// of the layer shader (a clip without an effect costs nothing). Reloaded when edited. The GL build translates
// the HLSL subset effects use (float3, lerp, saturate...) to GLSL with macros.
struct Effect {
    std::string name;          // file name without .hlsl
    std::wstring path;
    double mtime = 0;
    std::string error;         // compile error (the last good shader stays, if any)
#ifdef CORTE_D3D11
    ComPtr<ID3D11PixelShader> ps;
    bool ok() const { return ps != nullptr; }
#else
    unsigned prog = 0;
    bool ok() const { return prog != 0; }
#endif
};

// One video/image layer drawn into the composite target.
struct LayerParams {
    float x0, y0, x1, y1;          // destination rect in target pixels
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
    float opacity = 1, brightness = 0, contrast = 1, saturation = 1;
    int mode = 0;                  // 0 = NV12 planes (t0 = Y, t1 = UV), 1 = RGBA texture in t0
    bool bt601 = false;
    bool fullRange = false;
    const Effect* fx = nullptr;    // effect shader (null = plain layer)
    float amount = 1, time = 0;    // effect intensity 0..1, seconds since the clip started
};

class Gpu {
public:
    int backW = 0, backH = 0;
    Font fontS, fontL;
    float whiteU = 0, whiteV = 0;
    std::string adapterName;
    bool hwVideo = false;

    // window: HWND (D3D11) or SDL_Window* (GL); null = headless (--selftest / --bench)
    bool init(void* window, float uiScale, std::string& err);
    void shutdown();
    bool resize(int w, int h);
    void present(bool vsync);
    bool rebuildFonts(float uiScale);

    void clear(RenderTarget& rt, float r, float g, float b);
    void drawLayer(RenderTarget& rt, GpuView* t0, GpuView* t1, const LayerParams& p);
    // Converts a BGRA composite into Y (R8, full size) + UV (R8G8, half size), BT.709 limited range.
    void toNV12(RenderTarget& src, RenderTarget& yRT, RenderTarget& uvRT);
    // UI into the window's back buffer (target null) or an offscreen target (selftest screenshots)
    void drawUI(RenderTarget* target, int w, int h, float scale, const std::vector<UIVert>& v,
                const std::vector<DrawCmd>& cmds, float cr, float cg, float cb);
    void unbind();   // done drawing offscreen for now
    // BGRA8 target -> tightly packed BGRA bytes (alpha forced to 255)
    bool readPixels(RenderTarget& rt, std::vector<uint8_t>& bgra);

    // Saves a BGRA target as an image: JPEG (quality 95) when path ends in .jpg/.jpeg, PNG otherwise.
    bool saveImage(RenderTarget& rt, const std::wstring& path);
    bool savePNG(RenderTarget& rt, const std::wstring& path) { return saveImage(rt, path); }
    bool loadImage(const std::wstring& path, ViewRef& view, int& w, int& h, std::string& err);

    std::vector<Effect> effects;
    std::wstring effectsDir;
    // Rescans effectsDir: new files are compiled, edited ones recompiled, deleted ones dropped (gpu_common.cpp).
    // Returns true when something changed.
    bool reloadEffects();
    const Effect* effect(const std::string& name) const;
    bool compileEffect(const std::string& code, Effect& e, std::string& err);   // backend

#ifdef CORTE_D3D11
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11RenderTargetView> backRTV;
    ViewRef fontSRV;

private:
    ComPtr<ID3D11VertexShader> uiVS, layerVS, fullVS;
    ComPtr<ID3D11PixelShader> uiPS, layerPS, yPS, uvPS;
    ComPtr<ID3D11InputLayout> uiIL;
    ComPtr<ID3D11Buffer> uiVB, cb;
    UINT uiVBCap = 0;
    ComPtr<ID3D11SamplerState> linear, point;
    ComPtr<ID3D11BlendState> alphaBlend, noBlend;
    ComPtr<ID3D11RasterizerState> rsScissor, rsNoScissor;
    HWND hwnd = nullptr;
    bool buildShaders(std::string& err);
    void setViewport(int w, int h);
    void updateCB(const void* data, size_t size);
#else
    void* window = nullptr;    // SDL_Window*
    void* glctx = nullptr;     // SDL_GLContext
    bool ownWindow = false;    // headless: a hidden window we made ourselves
    ViewRef fontTex;
    int maxTex = 4096;

private:
    unsigned uiProg = 0, layerProg = 0, yProg = 0, uvProg = 0;
    unsigned uiVAO = 0, uiVBO = 0, emptyVAO = 0;
    size_t uiVBCap = 0;
    unsigned sLin = 0, sPt = 0;   // samplers
    std::string layerSrc;         // layer fragment shader source (effects are spliced into it)
    bool buildShaders(std::string& err);
    void setLayerUniforms(unsigned prog, RenderTarget& rt, const LayerParams& p);
#endif
    bool buildFontAtlas(float uiScale);
};
