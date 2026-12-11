// Gpu on OpenGL 3.3 core (SDL2 context). Mirrors win/gpu_d3d11.cpp: same shaders (GLSL here), same layout.
//
// Orientation: every texture keeps row 0 = top of the picture (as Direct3D does). Uploads already are; for
// render targets the vertex shaders flip Y when drawing into an FBO, so readbacks and sampling stay top-down.
#include "../gpu.h"
#include "gl.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
}

#define CORTE_GL_DEF(name) decltype(p_##name) p_##name = nullptr;
CORTE_GL_FUNCS(CORTE_GL_DEF)
#undef CORTE_GL_DEF

static std::thread::id gGLThread;
static bool gGLAlive = false;

bool glThreadOK() { return gGLAlive && std::this_thread::get_id() == gGLThread; }

bool loadGL(std::string& missing) {
#define CORTE_GL_LOAD(name)                                                       \
    p_##name = (decltype(p_##name))SDL_GL_GetProcAddress(#name);                  \
    if (!p_##name) missing += std::string(missing.empty() ? "" : ", ") + #name;
    CORTE_GL_FUNCS(CORTE_GL_LOAD)
#undef CORTE_GL_LOAD
    return missing.empty();
}

GpuView::~GpuView() {
    if (tex && glThreadOK()) glDeleteTextures(1, &tex);
}

RenderTarget::~RenderTarget() {
    if (fbo && glThreadOK()) glDeleteFramebuffers(1, &fbo);
}

static void glFormat(PixFmt f, GLint& internal, GLenum& format) {
    switch (f) {
    case PixFmt::R8: internal = GL_R8; format = GL_RED; break;
    case PixFmt::RG8: internal = GL_RG8; format = GL_RG; break;
    default: internal = GL_RGBA8; format = GL_BGRA; break;
    }
}

static int bytesPerPixel(PixFmt f) { return f == PixFmt::R8 ? 1 : (f == PixFmt::RG8 ? 2 : 4); }

// A texture of w x h; data may be null. pitch in pixels (0 = tight).
static ViewRef makeTexture(int w, int h, PixFmt f, const void* data, int pitch) {
    auto v = std::make_shared<GpuView>();
    v->w = w; v->h = h; v->fmt = f;
    GLint internal; GLenum format;
    glFormat(f, internal, format);
    glGenTextures(1, &v->tex);
    glBindTexture(GL_TEXTURE_2D, v->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, pitch);
    glTexImage2D(GL_TEXTURE_2D, 0, internal, w, h, 0, format, GL_UNSIGNED_BYTE, data);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    return v;
}

// Uploads into an existing texture of the same size/format (or makes a new one).
void glUpload(ViewRef& v, int w, int h, PixFmt f, const void* data, int pitch) {
    if (!v || v->w != w || v->h != h || v->fmt != f) { v = makeTexture(w, h, f, data, pitch); return; }
    GLint internal; GLenum format;
    glFormat(f, internal, format);
    glBindTexture(GL_TEXTURE_2D, v->tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, pitch);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, GL_UNSIGNED_BYTE, data);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

bool RenderTarget::ensure(Gpu&, int nw, int nh, PixFmt f) {
    if (view && fbo && w == nw && h == nh && fmt == f) return true;
    view.reset();
    if (fbo && glThreadOK()) glDeleteFramebuffers(1, &fbo);
    fbo = 0;
    w = h = 0;
    view = makeTexture(nw, nh, f, nullptr, 0);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, view->tex, 0);
    bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (!ok) { logf("GL: framebuffer %dx%d incompleto", nw, nh); return false; }
    w = nw; h = nh; fmt = f;
    return true;
}

// ---------------------------------------------------------------- shaders

static const char* kUIVS = R"(#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in vec4 aCol;
layout(location = 3) in float aMode;
uniform vec4 c0;      // invW, invH, scale, -
uniform float flipY;  // -1 when drawing into a texture
out vec2 vUV; out vec4 vCol; out float vMode;
void main() {
    vec2 px = aPos * c0.z;
    gl_Position = vec4(px.x * c0.x * 2.0 - 1.0, (1.0 - px.y * c0.y * 2.0) * flipY, 0.0, 1.0);
    vUV = aUV; vCol = aCol; vMode = aMode;
}
)";

static const char* kUIFS = R"(#version 330 core
uniform sampler2D t0;   // font atlas (R8)
uniform sampler2D t1;   // image
in vec2 vUV; in vec4 vCol; in float vMode;
out vec4 o;
void main() {
    if (vMode < 0.5) o = vec4(vCol.rgb, vCol.a * texture(t0, vUV).r);
    else o = texture(t1, vUV) * vCol;
}
)";

static const char* kLayerVS = R"(#version 330 core
uniform vec4 c0;      // dest x0,y0,x1,y1 (NDC, y up)
uniform vec4 c1;      // u0,v0,u1,v1
uniform float flipY;
out vec2 vUV;
void main() {
    vec2 q = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    vec2 p = mix(c0.xy, c0.zw, q);
    gl_Position = vec4(p.x, p.y * flipY, 0.0, 1.0);
    vUV = mix(c1.xy, c1.zw, q);
}
)";

// The effect's HLSL is spliced in at //@EFFECT; the macros cover the HLSL words effects use.
static const char* kLayerFS = R"(#version 330 core
uniform vec4 c1;   // u0,v0,u1,v1
uniform vec4 c2;   // opacity, brightness, contrast, saturation
uniform vec4 c3;   // mode, bt601, fullRange, -
uniform vec4 c4;   // effect amount, effect time
uniform sampler2D t0;
uniform sampler2D t1;
in vec2 vUV;
out vec4 o;
vec3 yuv2rgb(float y, vec2 c) {
    if (c3.z < 0.5) { y = (y - 16.0 / 255.0) * (255.0 / 219.0); c = (c - 128.0 / 255.0) * (255.0 / 224.0); }
    else c -= 128.0 / 255.0;
    if (c3.y < 0.5) return vec3(y + 1.5748 * c.y, y - 0.1873 * c.x - 0.4681 * c.y, y + 1.8556 * c.x);
    return vec3(y + 1.402 * c.y, y - 0.344136 * c.x - 0.714136 * c.y, y + 1.772 * c.x);
}
vec3 srcRGB(vec2 uv) {
    uv = clamp(uv, c1.xy, c1.zw);
    if (c3.x < 0.5) return clamp(yuv2rgb(texture(t0, uv).r, texture(t1, uv).rg), 0.0, 1.0);
    return texture(t0, uv).rgb;
}
vec2 srcTexel() { return 1.0 / vec2(textureSize(t0, 0)); }
vec2 uvMin() { return c1.xy; }
vec2 uvMax() { return c1.zw; }
#define amount c4.x
#define time c4.y
#define float2 vec2
#define float3 vec3
#define float4 vec4
#define lerp mix
#define saturate(x) clamp((x), 0.0, 1.0)
#define frac fract
#define fmod mod
#define rsqrt inversesqrt
#define atan2 atan
//@EFFECT
void main() {
    vec4 col;
    if (c3.x < 0.5) col = vec4(yuv2rgb(texture(t0, vUV).r, texture(t1, vUV).rg), 1.0);
    else col = texture(t0, vUV);
#ifdef CORTE_EFFECT
    col.rgb = effect(clamp(col.rgb, 0.0, 1.0), vUV);
#endif
    col.rgb = clamp(col.rgb, 0.0, 1.0) + c2.y;
    col.rgb = (col.rgb - 0.5) * c2.z + 0.5;
    float l = dot(col.rgb, vec3(0.2126, 0.7152, 0.0722));
    col.rgb = mix(vec3(l), col.rgb, c2.w);
    col.a *= c2.x;
    o = clamp(col, 0.0, 1.0);
}
)";

static const char* kFullVS = R"(#version 330 core
uniform float flipY;
out vec2 vUV;
void main() {
    vec2 uv = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(uv.x * 2.0 - 1.0, (1.0 - uv.y * 2.0) * flipY, 0.0, 1.0);
    vUV = uv;
}
)";

static const char* kYFS = R"(#version 330 core
uniform sampler2D t0;
in vec2 vUV;
out vec4 o;
void main() {
    vec3 c = clamp(texture(t0, vUV).rgb, 0.0, 1.0);
    float y = dot(c, vec3(0.2126, 0.7152, 0.0722));
    o = vec4(y * (219.0 / 255.0) + 16.0 / 255.0, 0.0, 0.0, 1.0);
}
)";

static const char* kUVFS = R"(#version 330 core
uniform sampler2D t0;
in vec2 vUV;
out vec4 o;
void main() {
    vec3 c = clamp(texture(t0, vUV).rgb, 0.0, 1.0);   // half-res target: bilinear tap = 2x2 average
    float y = dot(c, vec3(0.2126, 0.7152, 0.0722));
    vec2 cc = vec2((c.b - y) / 1.8556, (c.r - y) / 1.5748);
    o = vec4(cc * (224.0 / 255.0) + 128.0 / 255.0, 0.0, 1.0);
}
)";

static GLuint compileShader(GLenum type, const std::string& src, std::string& err) {
    GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096] = {};
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        err = log;
        while (!err.empty() && (err.back() == '\n' || err.back() == '\r')) err.pop_back();
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint linkProgram(const std::string& vs, const std::string& fs, std::string& err) {
    GLuint v = compileShader(GL_VERTEX_SHADER, vs, err);
    if (!v) return 0;
    GLuint f = compileShader(GL_FRAGMENT_SHADER, fs, err);
    if (!f) { glDeleteShader(v); return 0; }
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096] = {};
        glGetProgramInfoLog(p, sizeof log, nullptr, log);
        err = log;
        glDeleteProgram(p);
        return 0;
    }
    glUseProgram(p);
    GLint l0 = glGetUniformLocation(p, "t0"), l1 = glGetUniformLocation(p, "t1");
    if (l0 >= 0) glUniform1i(l0, 0);
    if (l1 >= 0) glUniform1i(l1, 1);
    glUseProgram(0);
    return p;
}

bool Gpu::buildShaders(std::string& err) {
    std::string e;
    uiProg = linkProgram(kUIVS, kUIFS, e);
    if (!uiProg) { err = "shader da UI: " + e; return false; }
    layerSrc = kLayerFS;
    layerProg = linkProgram(kLayerVS, layerSrc, e);
    if (!layerProg) { err = "shader de camada: " + e; return false; }
    yProg = linkProgram(kFullVS, kYFS, e);
    uvProg = yProg ? linkProgram(kFullVS, kUVFS, e) : 0;
    if (!yProg || !uvProg) { err = "shader NV12: " + e; return false; }

    glGenVertexArrays(1, &uiVAO);
    glGenBuffers(1, &uiVBO);
    glBindVertexArray(uiVAO);
    glBindBuffer(GL_ARRAY_BUFFER, uiVBO);
    const GLsizei st = sizeof(UIVert);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, st, (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, st, (void*)8);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, st, (void*)16);
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, st, (void*)32);
    glBindVertexArray(0);
    glGenVertexArrays(1, &emptyVAO);

    glGenSamplers(1, &sLin);
    glSamplerParameteri(sLin, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(sLin, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(sLin, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(sLin, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenSamplers(1, &sPt);
    glSamplerParameteri(sPt, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glSamplerParameteri(sPt, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glSamplerParameteri(sPt, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(sPt, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return true;
}

bool Gpu::compileEffect(const std::string& code, Effect& e, std::string& err) {
    std::string src = layerSrc;
    size_t at = src.find("//@EFFECT");
    size_t nl = src.find('\n');   // after #version
    std::string fs = src.substr(0, nl + 1) + "#define CORTE_EFFECT 1\n" + src.substr(nl + 1, at - nl - 1) + "#line 1\n" +
                     code + "\n" + src.substr(at);
    GLuint p = linkProgram(kLayerVS, fs, err);
    if (!p) return false;
    if (e.prog) glDeleteProgram(e.prog);
    e.prog = p;
    return true;
}

// ---------------------------------------------------------------- device

bool Gpu::init(void* wnd, float uiScale, std::string& err) {
    if (!(SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) && SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        err = std::string("SDL video: ") + SDL_GetError();
        return false;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    window = wnd;
    if (!window) {   // headless: a hidden 1x1 window just to own the context
        window = SDL_CreateWindow("corte", 0, 0, 16, 16, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
        ownWindow = true;
        if (!window) { err = std::string("SDL_CreateWindow: ") + SDL_GetError(); return false; }
    }
    glctx = SDL_GL_CreateContext((SDL_Window*)window);
    if (!glctx) { err = std::string("OpenGL 3.3 indisponivel: ") + SDL_GetError(); return false; }
    SDL_GL_MakeCurrent((SDL_Window*)window, (SDL_GLContext)glctx);
    std::string missing;
    if (!loadGL(missing)) { err = "funcoes OpenGL faltando: " + missing; return false; }
    gGLThread = std::this_thread::get_id();
    gGLAlive = true;
    const char* r = (const char*)glGetString(GL_RENDERER);
    const char* v = (const char*)glGetString(GL_VERSION);
    adapterName = r ? r : "OpenGL";
    logf("OpenGL: %s / %s", adapterName.c_str(), v ? v : "?");
    hwVideo = true;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
    if (!buildShaders(err)) return false;
    if (!buildFontAtlas(uiScale)) { err = "atlas de fonte falhou"; return false; }
    int dw = 0, dh = 0;
    SDL_GL_GetDrawableSize((SDL_Window*)window, &dw, &dh);
    backW = dw; backH = dh;
    return true;
}

void Gpu::shutdown() {
    if (!gGLAlive) return;
    effects.clear();   // programs are leaked with the context, which goes away right here
    fontTex.reset();
    gGLAlive = false;
    if (glctx) SDL_GL_DeleteContext((SDL_GLContext)glctx);
    glctx = nullptr;
    if (ownWindow && window) SDL_DestroyWindow((SDL_Window*)window);
    window = nullptr;
}

bool Gpu::resize(int w, int h) {
    backW = std::max(1, w);
    backH = std::max(1, h);
    return true;
}

void Gpu::present(bool vsync) {
    static int lastVsync = -1;
    if (lastVsync != (int)vsync) { SDL_GL_SetSwapInterval(vsync ? 1 : 0); lastVsync = vsync; }
    SDL_GL_SwapWindow((SDL_Window*)window);
}

bool Gpu::buildFontAtlas(float uiScale) {
    const int W = 1024, H = 1024;
    std::vector<uint8_t> a;
    if (!rasterizeFonts(uiScale, fontS, fontL, a, W, H)) return false;
    for (int yy = H - 4; yy < H; yy++)
        for (int xx = W - 4; xx < W; xx++) a[(size_t)yy * W + xx] = 255;
    whiteU = (W - 2) / (float)W;
    whiteV = (H - 2) / (float)H;
    fontTex = makeTexture(W, H, PixFmt::R8, a.data(), 0);
    return true;
}

bool Gpu::rebuildFonts(float uiScale) { return buildFontAtlas(uiScale); }

void Gpu::unbind() { glBindFramebuffer(GL_FRAMEBUFFER, 0); }

void Gpu::clear(RenderTarget& rt, float r, float g, float b) {
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(r, g, b, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}

static void bindTex(int unit, GpuView* v, GLuint sampler) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, v ? v->tex : 0);
    glBindSampler(unit, sampler);
}

void Gpu::drawLayer(RenderTarget& rt, GpuView* a, GpuView* b, const LayerParams& p) {
    GLuint prog = p.fx && p.fx->prog ? p.fx->prog : layerProg;
    glUseProgram(prog);
    glUniform4f(glGetUniformLocation(prog, "c0"), p.x0 / rt.w * 2 - 1, 1 - p.y0 / rt.h * 2, p.x1 / rt.w * 2 - 1, 1 - p.y1 / rt.h * 2);
    glUniform4f(glGetUniformLocation(prog, "c1"), p.u0, p.v0, p.u1, p.v1);
    glUniform4f(glGetUniformLocation(prog, "c2"), p.opacity, p.brightness, p.contrast, p.saturation);
    glUniform4f(glGetUniformLocation(prog, "c3"), (float)p.mode, p.bt601 ? 1.f : 0.f, p.fullRange ? 1.f : 0.f, 0);
    glUniform4f(glGetUniformLocation(prog, "c4"), p.amount, p.time, 0, 0);
    glUniform1f(glGetUniformLocation(prog, "flipY"), -1.f);
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
    glViewport(0, 0, rt.w, rt.h);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    bindTex(0, a, sLin);
    bindTex(1, b, sLin);
    glBindVertexArray(emptyVAO);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
}

void Gpu::toNV12(RenderTarget& src, RenderTarget& yRT, RenderTarget& uvRT) {
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glBindVertexArray(emptyVAO);
    for (int pass = 0; pass < 2; pass++) {
        RenderTarget& dst = pass == 0 ? yRT : uvRT;
        GLuint prog = pass == 0 ? yProg : uvProg;
        glUseProgram(prog);
        glUniform1f(glGetUniformLocation(prog, "flipY"), -1.f);
        glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
        glViewport(0, 0, dst.w, dst.h);
        bindTex(0, raw(src.view), sLin);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void Gpu::drawUI(RenderTarget* target, int w, int h, float scale, const std::vector<UIVert>& v,
                 const std::vector<DrawCmd>& cmds, float cr, float cg, float cb) {
    glBindFramebuffer(GL_FRAMEBUFFER, target ? target->fbo : 0);
    glViewport(0, 0, w, h);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(cr, cg, cb, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (v.empty()) return;
    glBindVertexArray(uiVAO);
    glBindBuffer(GL_ARRAY_BUFFER, uiVBO);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(v.size() * sizeof(UIVert)), v.data(), GL_STREAM_DRAW);
    glUseProgram(uiProg);
    glUniform4f(glGetUniformLocation(uiProg, "c0"), 1.f / w, 1.f / h, scale, 0);
    glUniform1f(glGetUniformLocation(uiProg, "flipY"), target ? -1.f : 1.f);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_SCISSOR_TEST);
    bindTex(0, raw(fontTex), sPt);
    for (auto& c : cmds) {
        if (!c.count) continue;
        int l = clampv(c.clip.l, 0, w), r = clampv(c.clip.r, 0, w), t = clampv(c.clip.t, 0, h), b = clampv(c.clip.b, 0, h);
        if (r <= l || b <= t) continue;
        // window: GL's origin is bottom-left; an FBO here is drawn flipped, so its rows are already top-down
        glScissor(l, target ? t : h - b, r - l, b - t);
        bindTex(1, c.img, sLin);
        glDrawArrays(GL_TRIANGLES, (GLint)c.first, (GLsizei)c.count);
    }
    glDisable(GL_SCISSOR_TEST);
    glBindVertexArray(0);
}

bool Gpu::readPixels(RenderTarget& rt, std::vector<uint8_t>& out) {
    if (!rt.fbo) return false;
    int bpp = bytesPerPixel(rt.fmt);
    GLint internal; GLenum format;
    glFormat(rt.fmt, internal, format);
    out.resize((size_t)rt.w * rt.h * bpp);
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, rt.w, rt.h, format, GL_UNSIGNED_BYTE, out.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (rt.fmt == PixFmt::BGRA8)
        for (size_t i = 3; i < out.size(); i += 4) out[i] = 255;
    return true;
}

// ---------------------------------------------------------------- images (FFmpeg's own PNG/JPEG codecs)

bool Gpu::saveImage(RenderTarget& rt, const std::wstring& path) {
    std::vector<uint8_t> px;
    if (!readPixels(rt, px)) return false;
    std::string ext = lowerExt(path);
    bool jpeg = ext == "jpg" || ext == "jpeg";
    const AVCodec* codec = avcodec_find_encoder(jpeg ? AV_CODEC_ID_MJPEG : AV_CODEC_ID_PNG);
    if (!codec) return false;
    AVCodecContext* cc = avcodec_alloc_context3(codec);
    cc->width = rt.w; cc->height = rt.h;
    cc->time_base = {1, 25};
    cc->pix_fmt = jpeg ? AV_PIX_FMT_YUVJ444P : AV_PIX_FMT_RGB24;
    if (jpeg) {   // ~quality 95
        cc->flags |= AV_CODEC_FLAG_QSCALE;
        cc->global_quality = FF_QP2LAMBDA * 2;
        cc->qmin = cc->qmax = 2;
    }
    bool ok = false;
    AVFrame* f = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    if (avcodec_open2(cc, codec, nullptr) >= 0) {
        f->format = cc->pix_fmt; f->width = rt.w; f->height = rt.h;
        av_frame_get_buffer(f, 0);
        SwsContext* sws = sws_getContext(rt.w, rt.h, AV_PIX_FMT_BGRA, rt.w, rt.h, cc->pix_fmt, SWS_POINT, nullptr, nullptr, nullptr);
        const uint8_t* srcData[1] = {px.data()};
        int srcLines[1] = {rt.w * 4};
        sws_scale(sws, srcData, srcLines, 0, rt.h, f->data, f->linesize);
        sws_freeContext(sws);
        f->pts = 0;
        if (avcodec_send_frame(cc, f) >= 0 && avcodec_send_frame(cc, nullptr) >= 0 && avcodec_receive_packet(cc, pkt) >= 0) {
            if (FILE* out = plat::open(path, "wb")) {
                ok = fwrite(pkt->data, 1, pkt->size, out) == (size_t)pkt->size;
                ok = fclose(out) == 0 && ok;
            }
        }
    }
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&cc);
    return ok;
}

bool Gpu::loadImage(const std::wstring& path, ViewRef& view, int& w, int& h, std::string& err) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, narrow(path).c_str(), nullptr, nullptr) < 0) { err = "imagem não reconhecida"; return false; }
    bool ok = false;
    AVCodecContext* cc = nullptr;
    AVFrame* f = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    int si = avformat_find_stream_info(fmt, nullptr) >= 0 ? av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0) : -1;
    if (si >= 0) {
        const AVCodec* codec = avcodec_find_decoder(fmt->streams[si]->codecpar->codec_id);
        cc = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (cc && avcodec_parameters_to_context(cc, fmt->streams[si]->codecpar) >= 0 && avcodec_open2(cc, codec, nullptr) >= 0) {
            bool got = false;
            while (!got && av_read_frame(fmt, pkt) >= 0) {
                if (pkt->stream_index == si && avcodec_send_packet(cc, pkt) >= 0) got = avcodec_receive_frame(cc, f) >= 0;
                av_packet_unref(pkt);
            }
            if (!got) { avcodec_send_packet(cc, nullptr); got = avcodec_receive_frame(cc, f) >= 0; }
            if (got) {
                int iw = f->width, ih = f->height;
                float s = std::max(iw, ih) > maxTex ? (float)maxTex / std::max(iw, ih) : 1.f;
                int nw = std::max(1, (int)(iw * s)), nh = std::max(1, (int)(ih * s));
                std::vector<uint8_t> px((size_t)nw * nh * 4);
                SwsContext* sws = sws_getContext(iw, ih, (AVPixelFormat)f->format, nw, nh, AV_PIX_FMT_BGRA, SWS_BICUBIC,
                                                 nullptr, nullptr, nullptr);
                if (sws) {
                    uint8_t* dst[1] = {px.data()};
                    int dl[1] = {nw * 4};
                    sws_scale(sws, f->data, f->linesize, 0, ih, dst, dl);
                    sws_freeContext(sws);
                    view = makeTexture(nw, nh, PixFmt::BGRA8, px.data(), 0);
                    w = nw; h = nh;
                    ok = true;
                }
            }
        }
    }
    if (!ok && err.empty()) err = "leitura de imagem falhou";
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&cc);
    avformat_close_input(&fmt);
    return ok;
}
