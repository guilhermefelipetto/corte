#include "../gpu.h"
#include <d3dcompiler.h>
#include <wincodec.h>

static const char* kShaders = R"(
cbuffer CB : register(b0) {
    float4 c0;   // ui: invW, invH, scale, -      layer: dest x0,y0,x1,y1 (NDC)
    float4 c1;   // layer: u0,v0,u1,v1
    float4 c2;   // layer: opacity, brightness, contrast, saturation
    float4 c3;   // layer: mode, bt601, fullRange, -
    float4 c4;   // layer: effect amount, effect time, -, -
};
Texture2D t0 : register(t0);
Texture2D t1 : register(t1);
SamplerState sLin : register(s0);
SamplerState sPt : register(s1);

struct UIIn { float2 p : POSITION; float2 uv : TEXCOORD0; float4 c : COLOR; float m : TEXCOORD1; };
struct UIOut { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 c : COLOR; float m : TEXCOORD1; };
UIOut uiVS(UIIn i) {
    UIOut o;
    float2 px = i.p * c0.z;
    o.p = float4(px.x * c0.x * 2 - 1, 1 - px.y * c0.y * 2, 0, 1);
    o.uv = i.uv; o.c = i.c; o.m = i.m;
    return o;
}
float4 uiPS(UIOut i) : SV_Target {
    if (i.m < 0.5) return float4(i.c.rgb, i.c.a * t0.Sample(sPt, i.uv).r);
    return t1.Sample(sLin, i.uv) * i.c;
}

struct VO { float4 p : SV_Position; float2 uv : TEXCOORD0; };
VO layerVS(uint id : SV_VertexID) {
    float2 q = float2(id & 1, id >> 1);
    VO o;
    o.p = float4(lerp(c0.x, c0.z, q.x), lerp(c0.y, c0.w, q.y), 0, 1);
    o.uv = lerp(c1.xy, c1.zw, q);
    return o;
}
float3 yuv2rgb(float y, float2 c) {
    if (c3.z < 0.5) { y = (y - 16.0 / 255.0) * (255.0 / 219.0); c = (c - 128.0 / 255.0) * (255.0 / 224.0); }
    else c -= 128.0 / 255.0;
    if (c3.y < 0.5) return float3(y + 1.5748 * c.y, y - 0.1873 * c.x - 0.4681 * c.y, y + 1.8556 * c.x);
    return float3(y + 1.402 * c.y, y - 0.344136 * c.x - 0.714136 * c.y, y + 1.772 * c.x);
}
// ---- for effects: the layer's own picture at any uv, its texel size, its uv rectangle, the knobs
float3 srcRGB(float2 uv) {
    uv = clamp(uv, c1.xy, c1.zw);
    if (c3.x < 0.5) return saturate(yuv2rgb(t0.Sample(sLin, uv).r, t1.Sample(sLin, uv).rg));
    return t0.Sample(sLin, uv).rgb;
}
float2 srcTexel() { float w, h; t0.GetDimensions(w, h); return 1.0 / float2(w, h); }
float2 uvMin() { return c1.xy; }
float2 uvMax() { return c1.zw; }
#define amount c4.x
#define time c4.y
//@EFFECT
float4 layerPS(VO i) : SV_Target {
    float4 col;
    if (c3.x < 0.5) col = float4(yuv2rgb(t0.Sample(sLin, i.uv).r, t1.Sample(sLin, i.uv).rg), 1);
    else col = t0.Sample(sLin, i.uv);
#ifdef CORTE_EFFECT
    col.rgb = effect(saturate(col.rgb), i.uv);
#endif
    col.rgb = saturate(col.rgb) + c2.y;
    col.rgb = (col.rgb - 0.5) * c2.z + 0.5;
    float l = dot(col.rgb, float3(0.2126, 0.7152, 0.0722));
    col.rgb = lerp(l.xxx, col.rgb, c2.w);
    col.a *= c2.x;
    return saturate(col);
}

VO fullVS(uint id : SV_VertexID) {
    VO o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uv;
    return o;
}
float yPS(VO i) : SV_Target {
    float3 c = saturate(t0.Sample(sLin, i.uv).rgb);
    float y = dot(c, float3(0.2126, 0.7152, 0.0722));
    return y * (219.0 / 255.0) + 16.0 / 255.0;
}
float2 uvPS(VO i) : SV_Target {
    float3 c = saturate(t0.Sample(sLin, i.uv).rgb);   // half-res target: bilinear tap = 2x2 average
    float y = dot(c, float3(0.2126, 0.7152, 0.0722));
    float2 cc = float2((c.b - y) / 1.8556, (c.r - y) / 1.5748);
    return cc * (224.0 / 255.0) + 128.0 / 255.0;
}
)";

static DXGI_FORMAT dxgi(PixFmt f) {
    return f == PixFmt::R8 ? DXGI_FORMAT_R8_UNORM : (f == PixFmt::RG8 ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM);
}

bool RenderTarget::ensure(Gpu& g, int nw, int nh, PixFmt f) {
    if (tex && w == nw && h == nh && fmt == f) return true;
    tex.Reset(); rtv.Reset(); view.Reset();
    w = h = 0;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = (UINT)nw; d.Height = (UINT)nh; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = dxgi(f); d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g.dev->CreateTexture2D(&d, nullptr, &tex))) return false;
    if (FAILED(g.dev->CreateRenderTargetView(tex.Get(), nullptr, &rtv))) return false;
    if (FAILED(g.dev->CreateShaderResourceView(tex.Get(), nullptr, &view))) return false;
    w = nw; h = nh; fmt = f;
    return true;
}

static ComPtr<ID3DBlob> compile(const char* entry, const char* target, std::string& err) {
    ComPtr<ID3DBlob> code, msg;
    HRESULT hr = D3DCompile(kShaders, strlen(kShaders), "corte", nullptr, nullptr, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &msg);
    if (FAILED(hr)) {
        err += std::string("shader ") + entry + ": " + (msg ? (const char*)msg->GetBufferPointer() : "?") + "\n";
        return nullptr;
    }
    return code;
}

bool Gpu::compileEffect(const std::string& code, Effect& e, std::string& err) {
    std::string src = kShaders;
    size_t at = src.find("//@EFFECT");
    src = "#define CORTE_EFFECT 1\n" + src.substr(0, at) + "#line 1 \"efeito\"\n" + code + "\n#line 1000 \"corte\"\n" + src.substr(at);
    ComPtr<ID3DBlob> blob, msg;
    HRESULT hr = D3DCompile(src.data(), src.size(), "efeito", nullptr, nullptr, "layerPS", "ps_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &msg);
    if (FAILED(hr)) {
        err = msg ? (const char*)msg->GetBufferPointer() : "erro de compilação";
        while (!err.empty() && (err.back() == '\n' || err.back() == '\r')) err.pop_back();
        return false;
    }
    ComPtr<ID3D11PixelShader> ps;
    if (FAILED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &ps))) return false;
    e.ps = ps;
    return true;
}

void Gpu::shutdown() {}

void Gpu::unbind() { ctx->OMSetRenderTargets(0, nullptr, nullptr); }

bool Gpu::init(void* wnd, float uiScale, std::string& err) {
    hwnd = (HWND)wnd;
    D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, fls, 2, D3D11_SDK_VERSION,
                                   &dev, nullptr, &ctx);
    hwVideo = SUCCEEDED(hr);
    if (FAILED(hr)) {
        flags &= ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, fls, 2, D3D11_SDK_VERSION,
                               &dev, nullptr, &ctx);
    }
    if (FAILED(hr)) { err = "D3D11CreateDevice falhou"; return false; }

    // Media Foundation decodes on its own threads with this same device.
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIDevice> dxgiDev;
    dev.As(&dxgiDev);
    ComPtr<IDXGIAdapter> adapter;
    dxgiDev->GetAdapter(&adapter);
    DXGI_ADAPTER_DESC ad;
    adapter->GetDesc(&ad);
    adapterName = narrow(ad.Description);

    if (hwnd) {
        ComPtr<IDXGIFactory2> factory;
        adapter->GetParent(IID_PPV_ARGS(&factory));
        RECT rc;
        GetClientRect(hwnd, &rc);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = std::max<LONG>(1, rc.right); sd.Height = std::max<LONG>(1, rc.bottom);
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(factory->CreateSwapChainForHwnd(dev.Get(), hwnd, &sd, nullptr, nullptr, &swap))) {
            err = "CreateSwapChainForHwnd falhou";
            return false;
        }
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        // At most one frame queued ahead of the screen: the UI reacts to the mouse on the next refresh
        // instead of 2-3 frames later (the default), which is what made dragging feel "floaty".
        ComPtr<IDXGIDevice1> d1;
        if (SUCCEEDED(dev.As(&d1))) d1->SetMaximumFrameLatency(1);
        if (!resize(sd.Width, sd.Height)) { err = "back buffer falhou"; return false; }
    }
    if (!buildShaders(err)) return false;
    if (!buildFontAtlas(uiScale)) { err = "atlas de fonte falhou"; return false; }
    return true;
}

bool Gpu::resize(int w, int h) {
    if (!swap) return false;
    w = std::max(1, w); h = std::max(1, h);
    if (backRTV && w == backW && h == backH) return true;
    backRTV.Reset();
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    if (FAILED(swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0))) return false;
    ComPtr<ID3D11Texture2D> bb;
    swap->GetBuffer(0, IID_PPV_ARGS(&bb));
    if (FAILED(dev->CreateRenderTargetView(bb.Get(), nullptr, &backRTV))) return false;
    backW = w; backH = h;
    return true;
}

void Gpu::present(bool vsync) { if (swap) swap->Present(vsync ? 1 : 0, 0); }

bool Gpu::buildShaders(std::string& err) {
    auto vsUI = compile("uiVS", "vs_5_0", err), psUI = compile("uiPS", "ps_5_0", err);
    auto vsL = compile("layerVS", "vs_5_0", err), psL = compile("layerPS", "ps_5_0", err);
    auto vsF = compile("fullVS", "vs_5_0", err), psY = compile("yPS", "ps_5_0", err), psUV = compile("uvPS", "ps_5_0", err);
    if (!vsUI || !psUI || !vsL || !psL || !vsF || !psY || !psUV) return false;
    dev->CreateVertexShader(vsUI->GetBufferPointer(), vsUI->GetBufferSize(), nullptr, &uiVS);
    dev->CreatePixelShader(psUI->GetBufferPointer(), psUI->GetBufferSize(), nullptr, &uiPS);
    dev->CreateVertexShader(vsL->GetBufferPointer(), vsL->GetBufferSize(), nullptr, &layerVS);
    dev->CreatePixelShader(psL->GetBufferPointer(), psL->GetBufferSize(), nullptr, &layerPS);
    dev->CreateVertexShader(vsF->GetBufferPointer(), vsF->GetBufferSize(), nullptr, &fullVS);
    dev->CreatePixelShader(psY->GetBufferPointer(), psY->GetBufferSize(), nullptr, &yPS);
    dev->CreatePixelShader(psUV->GetBufferPointer(), psUV->GetBufferSize(), nullptr, &uvPS);
    D3D11_INPUT_ELEMENT_DESC il[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(dev->CreateInputLayout(il, 4, vsUI->GetBufferPointer(), vsUI->GetBufferSize(), &uiIL))) {
        err += "input layout falhou\n";
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 80; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    dev->CreateBuffer(&bd, nullptr, &cb);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    dev->CreateSamplerState(&sd, &linear);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    dev->CreateSamplerState(&sd, &point);

    D3D11_BLEND_DESC b{};
    auto& rt = b.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_SRC_ALPHA; rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE; rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState(&b, &alphaBlend);
    rt.BlendEnable = FALSE;
    dev->CreateBlendState(&b, &noBlend);

    D3D11_RASTERIZER_DESC r{};
    r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_NONE; r.DepthClipEnable = TRUE;
    dev->CreateRasterizerState(&r, &rsNoScissor);
    r.ScissorEnable = TRUE;
    dev->CreateRasterizerState(&r, &rsScissor);
    return true;
}

void Gpu::setViewport(int w, int h) {
    D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
    ctx->RSSetViewports(1, &vp);
}

void Gpu::updateCB(const void* data, size_t size) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memset(m.pData, 0, 80);
        memcpy(m.pData, data, std::min<size_t>(size, 80));
        ctx->Unmap(cb.Get(), 0);
    }
}

void Gpu::clear(RenderTarget& rt, float r, float g, float b) {
    float c[4] = {r, g, b, 1};
    ctx->ClearRenderTargetView(rt.rtv.Get(), c);
}

void Gpu::drawLayer(RenderTarget& rt, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, const LayerParams& p) {
    float d[20] = {
        p.x0 / rt.w * 2 - 1, 1 - p.y0 / rt.h * 2, p.x1 / rt.w * 2 - 1, 1 - p.y1 / rt.h * 2,
        p.u0, p.v0, p.u1, p.v1,
        p.opacity, p.brightness, p.contrast, p.saturation,
        (float)p.mode, p.bt601 ? 1.f : 0.f, p.fullRange ? 1.f : 0.f, 0,
        p.amount, p.time, 0, 0,
    };
    updateCB(d, sizeof(d));
    ctx->OMSetRenderTargets(1, rt.rtv.GetAddressOf(), nullptr);
    setViewport(rt.w, rt.h);
    ctx->OMSetBlendState(alphaBlend.Get(), nullptr, 0xffffffff);
    ctx->RSSetState(rsNoScissor.Get());
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(layerVS.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ctx->PSSetShader(p.fx && p.fx->ps ? p.fx->ps.Get() : layerPS.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ID3D11ShaderResourceView* srvs[2] = {a, b};
    ctx->PSSetShaderResources(0, 2, srvs);
    ID3D11SamplerState* ss[2] = {linear.Get(), point.Get()};
    ctx->PSSetSamplers(0, 2, ss);
    ctx->Draw(4, 0);
    ID3D11ShaderResourceView* none[2] = {};
    ctx->PSSetShaderResources(0, 2, none);
}

void Gpu::toNV12(RenderTarget& src, RenderTarget& yRT, RenderTarget& uvRT) {
    ctx->OMSetBlendState(noBlend.Get(), nullptr, 0xffffffff);
    ctx->RSSetState(rsNoScissor.Get());
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(fullVS.Get(), nullptr, 0);
    ID3D11SamplerState* ss[2] = {linear.Get(), point.Get()};
    ctx->PSSetSamplers(0, 2, ss);
    for (int pass = 0; pass < 2; pass++) {
        RenderTarget& dst = pass == 0 ? yRT : uvRT;
        ctx->OMSetRenderTargets(1, dst.rtv.GetAddressOf(), nullptr);
        setViewport(dst.w, dst.h);
        ctx->PSSetShader(pass == 0 ? yPS.Get() : uvPS.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 1, src.view.GetAddressOf());
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        ctx->PSSetShaderResources(0, 1, &none);
    }
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
}

void Gpu::drawUI(RenderTarget* target, int w, int h, float scale, const std::vector<UIVert>& v,
                 const std::vector<DrawCmd>& cmds, float cr, float cg, float cb_) {
    ID3D11RenderTargetView* rtv = target ? target->rtv.Get() : backRTV.Get();
    if (!rtv) return;
    float clr[4] = {cr, cg, cb_, 1};
    ctx->ClearRenderTargetView(rtv, clr);
    if (v.empty()) return;
    if (v.size() > uiVBCap) {
        uiVBCap = (UINT)(v.size() * 3 / 2 + 1024);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = uiVBCap * sizeof(UIVert);
        bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        uiVB.Reset();
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &uiVB))) { uiVBCap = 0; return; }
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(uiVB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    memcpy(m.pData, v.data(), v.size() * sizeof(UIVert));
    ctx->Unmap(uiVB.Get(), 0);

    float d[4] = {1.f / w, 1.f / h, scale, 0};
    updateCB(d, sizeof(d));
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    setViewport(w, h);
    ctx->OMSetBlendState(alphaBlend.Get(), nullptr, 0xffffffff);
    ctx->RSSetState(rsScissor.Get());
    UINT stride = sizeof(UIVert), off = 0;
    ctx->IASetVertexBuffers(0, 1, uiVB.GetAddressOf(), &stride, &off);
    ctx->IASetInputLayout(uiIL.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(uiVS.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ctx->PSSetShader(uiPS.Get(), nullptr, 0);
    ID3D11SamplerState* ss[2] = {linear.Get(), point.Get()};
    ctx->PSSetSamplers(0, 2, ss);
    for (auto& c : cmds) {
        if (!c.count) continue;
        ID3D11ShaderResourceView* srvs[2] = {fontSRV.Get(), c.img};
        ctx->PSSetShaderResources(0, 2, srvs);
        D3D11_RECT r{c.clip.l, c.clip.t, c.clip.r, c.clip.b};
        r.left = clampv<LONG>(r.left, 0, w); r.right = clampv<LONG>(r.right, 0, w);
        r.top = clampv<LONG>(r.top, 0, h); r.bottom = clampv<LONG>(r.bottom, 0, h);
        if (r.right <= r.left || r.bottom <= r.top) continue;
        ctx->RSSetScissorRects(1, &r);
        ctx->Draw(c.count, c.first);
    }
    ID3D11ShaderResourceView* none[2] = {};
    ctx->PSSetShaderResources(0, 2, none);
}

bool Gpu::buildFontAtlas(float uiScale) {
    const int W = 1024, H = 1024;
    std::vector<uint8_t> a;
    if (!rasterizeFonts(uiScale, fontS, fontL, a, W, H)) return false;
    for (int yy = H - 4; yy < H; yy++)
        for (int xx = W - 4; xx < W; xx++) a[(size_t)yy * W + xx] = 255;
    whiteU = (W - 2) / (float)W;
    whiteV = (H - 2) / (float)H;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{a.data(), (UINT)W, 0};
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(dev->CreateTexture2D(&td, &sd, &tex))) return false;
    fontSRV.Reset();
    return SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), nullptr, &fontSRV));
}

bool Gpu::rebuildFonts(float uiScale) { return buildFontAtlas(uiScale); }

// Intentionally never released: a static ComPtr would Release() after CoUninitialize and crash at exit.
static IWICImagingFactory* wic() {
    static IWICImagingFactory* f = nullptr;
    if (!f) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    return f;
}

bool Gpu::readPixels(RenderTarget& rt, std::vector<uint8_t>& out) {
    if (!rt.tex) return false;
    D3D11_TEXTURE2D_DESC d;
    rt.tex->GetDesc(&d);
    if (d.Format != DXGI_FORMAT_B8G8R8A8_UNORM && d.Format != DXGI_FORMAT_R8G8B8A8_UNORM) return false;
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return false;
    ctx->CopyResource(st.Get(), rt.tex.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    out.resize((size_t)d.Width * d.Height * 4);
    for (UINT y = 0; y < d.Height; y++) {
        uint8_t* dst = out.data() + (size_t)y * d.Width * 4;
        memcpy(dst, (uint8_t*)m.pData + (size_t)y * m.RowPitch, d.Width * 4);
        for (UINT x = 0; x < d.Width; x++) {
            if (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM) std::swap(dst[x * 4], dst[x * 4 + 2]);
            dst[x * 4 + 3] = 255;
        }
    }
    ctx->Unmap(st.Get(), 0);
    return true;
}

bool Gpu::saveImage(RenderTarget& rt, const std::wstring& path) {
    std::vector<uint8_t> px;
    if (!readPixels(rt, px)) return false;
    D3D11_TEXTURE2D_DESC d;
    rt.tex->GetDesc(&d);
    size_t dot = path.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot);
    for (auto& ch : ext) ch = (wchar_t)towlower(ch);
    bool jpeg = ext == L".jpg" || ext == L".jpeg";
    UINT bpp = 4;
    if (jpeg) {   // the JPEG encoder wants 24-bit BGR
        bpp = 3;
        for (size_t i = 0, n = (size_t)d.Width * d.Height; i < n; i++)
            memmove(&px[i * 3], &px[i * 4], 3);
        px.resize((size_t)d.Width * d.Height * 3);
    }
    auto f = wic();
    if (!f) return false;
    ComPtr<IWICStream> s;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    ComPtr<IPropertyBag2> props;
    if (FAILED(f->CreateStream(&s)) || FAILED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    if (FAILED(f->CreateEncoder(jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &enc))) return false;
    enc->Initialize(s.Get(), WICBitmapEncoderNoCache);
    enc->CreateNewFrame(&fr, &props);
    if (jpeg && props) {
        PROPBAG2 opt{};
        opt.pstrName = (LPOLESTR)L"ImageQuality";
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = 0.95f;
        props->Write(1, &opt, &v);
    }
    fr->Initialize(props.Get());
    fr->SetSize(d.Width, d.Height);
    WICPixelFormatGUID fmt = jpeg ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
    fr->SetPixelFormat(&fmt);
    if (FAILED(fr->WritePixels(d.Height, d.Width * bpp, (UINT)px.size(), px.data()))) return false;
    fr->Commit();
    return SUCCEEDED(enc->Commit());
}

bool Gpu::loadImage(const std::wstring& path, ViewRef& srv, int& w, int& h, std::string& err) {
    auto f = wic();
    if (!f) { err = "WIC indisponível"; return false; }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec))) {
        err = "imagem não reconhecida";
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> fr;
    dec->GetFrame(0, &fr);
    UINT iw = 0, ih = 0;
    fr->GetSize(&iw, &ih);
    ComPtr<IWICBitmapSource> src = fr;
    if (iw > 8192 || ih > 8192) {
        float s = 8192.f / std::max(iw, ih);
        ComPtr<IWICBitmapScaler> sc;
        f->CreateBitmapScaler(&sc);
        UINT nw = std::max(1u, (UINT)(iw * s)), nh = std::max(1u, (UINT)(ih * s));
        sc->Initialize(fr.Get(), nw, nh, WICBitmapInterpolationModeFant);
        src = sc;
        iw = nw; ih = nh;
    }
    ComPtr<IWICFormatConverter> cv;
    f->CreateFormatConverter(&cv);
    if (FAILED(cv->Initialize(src.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                              WICBitmapPaletteTypeCustom))) {
        err = "conversão de imagem falhou";
        return false;
    }
    std::vector<uint8_t> px((size_t)iw * ih * 4);
    if (FAILED(cv->CopyPixels(nullptr, iw * 4, (UINT)px.size(), px.data()))) { err = "leitura de imagem falhou"; return false; }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = iw; td.Height = ih; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{px.data(), iw * 4, 0};
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(dev->CreateTexture2D(&td, &sd, &tex))) { err = "textura de imagem falhou"; return false; }
    srv.Reset();
    if (FAILED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv))) return false;
    w = (int)iw; h = (int)ih;
    return true;
}
