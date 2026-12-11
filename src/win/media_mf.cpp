#include "../media.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <propvarutil.h>

// ---------------------------------------------------------------- VideoDecoder

VideoDecoder::~VideoDecoder() {
    if (rd) rd->Release();
}

bool VideoDecoder::open(Gpu& g, IMFDXGIDeviceManager* mgr, const std::wstring& path, std::string& err) {
    gpu = &g;
    for (int attempt = 0; attempt < 2; attempt++) {
        bool useHw = attempt == 0 && mgr;
        if (attempt == 1 && !mgr) break;
        ComPtr<IMFAttributes> a;
        MFCreateAttributes(&a, 4);
        if (useHw) {
            a->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, mgr);
            a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        } else {
            a->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        }
        if (rd) { rd->Release(); rd = nullptr; }
        HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), a.Get(), &rd);
        if (FAILED(hr)) { err = "não abriu o arquivo"; continue; }
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

        ComPtr<IMFMediaType> native;
        if (SUCCEEDED(rd->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native))) {
            UINT32 n = 0, d = 0;
            if (SUCCEEDED(MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &n, &d)) && n && d) frameDur = (double)d / n;
            UINT32 m = MFGetAttributeUINT32(native.Get(), MF_MT_YUV_MATRIX, 0);
            UINT32 hh = 0, ww = 0;
            MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &ww, &hh);
            bt601 = m == MFVideoTransferMatrix_BT601 || (m == 0 && hh > 0 && hh < 720);
            fullRange = MFGetAttributeUINT32(native.Get(), MF_MT_VIDEO_NOMINAL_RANGE, 0) == MFNominalRange_0_255;
        }
        ComPtr<IMFMediaType> t;
        MFCreateMediaType(&t);
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        hr = rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, t.Get());
        if (FAILED(hr)) { err = "decoder não suporta NV12"; continue; }
        readType();
        hardware = useHw;
        // Prime the first frame so we know whether this path really works.
        int r = 0, guard = 0;
        while ((r = readOne()) == 0 && guard++ < 64) {}
        if (r == 1 && have) {
            // MP4s with B-frames carry an edit list that Media Foundation ignores, so the first frame
            // shows up at +2..4 frames. Treat the first frame as media time 0, like ffmpeg/players do.
            if (cur > 0 && cur < 0.5) { tsOffset = cur; cur = 0; }
            if (tsOffset > 0) logf("decoder: compensando atraso de %.1f ms do edit list", tsOffset * 1000);
            err.clear();
            return true;
        }
        err = "nenhum frame decodificado";
        have = false; eos = false;
    }
    return false;
}

void VideoDecoder::readType() {
    ComPtr<IMFMediaType> t;
    if (FAILED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &t))) return;
    UINT32 w = 0, h = 0;
    MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);
    codedW = (int)w; codedH = (int)h;
    dispW = codedW; dispH = codedH;
    MFVideoArea area{};
    UINT32 sz = 0;
    if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof(area), &sz)) ||
        SUCCEEDED(t->GetBlob(MF_MT_GEOMETRIC_APERTURE, (UINT8*)&area, sizeof(area), &sz))) {
        if (area.Area.cx > 0 && area.Area.cy > 0) { dispW = area.Area.cx; dispH = area.Area.cy; }
    }
    stride = (long)(INT32)MFGetAttributeUINT32(t.Get(), MF_MT_DEFAULT_STRIDE, (UINT32)codedW);
    if (stride <= 0) stride = codedW;
}

static bool makePlaneViews(ID3D11Device* dev, ID3D11Texture2D* tex, ComPtr<ID3D11ShaderResourceView>& y,
                           ComPtr<ID3D11ShaderResourceView>& uv) {
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    d.Texture2D.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8_UNORM;
    y.Reset(); uv.Reset();
    if (FAILED(dev->CreateShaderResourceView(tex, &d, &y))) return false;
    d.Format = DXGI_FORMAT_R8G8_UNORM;
    return SUCCEEDED(dev->CreateShaderResourceView(tex, &d, &uv));
}

int VideoDecoder::readOne() {
    DWORD idx = 0, flags = 0;
    LONGLONG ts = 0;
    ComPtr<IMFSample> s;
    HRESULT hr = rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &s);
    if (FAILED(hr)) { eos = true; return -1; }
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { eos = true; return -1; }
    if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) readType();
    if (!s) return 0;
    LONGLONG dur = 0;
    s->GetSampleDuration(&dur);
    ComPtr<IMFMediaBuffer> b;
    if (FAILED(s->GetBufferByIndex(0, &b))) return 0;

    ComPtr<IMFDXGIBuffer> db;
    if (SUCCEEDED(b.As(&db))) {
        ComPtr<ID3D11Texture2D> tex;
        UINT sub = 0;
        if (FAILED(db->GetResource(IID_PPV_ARGS(&tex)))) return 0;
        db->GetSubresourceIndex(&sub);
        D3D11_TEXTURE2D_DESC d;
        tex->GetDesc(&d);
        if (d.Format != DXGI_FORMAT_NV12) {
            if (!loggedFmt) { logf("decoder: formato de textura %d nao suportado", (int)d.Format); loggedFmt = true; }
            return 0;
        }
        if (!nv12 || texW != d.Width || texH != d.Height) {
            D3D11_TEXTURE2D_DESC nd{};
            nd.Width = d.Width; nd.Height = d.Height; nd.MipLevels = 1; nd.ArraySize = 1;
            nd.Format = DXGI_FORMAT_NV12; nd.SampleDesc.Count = 1; nd.Usage = D3D11_USAGE_DEFAULT;
            nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            nv12.Reset();
            if (FAILED(gpu->dev->CreateTexture2D(&nd, nullptr, &nv12)) || !makePlaneViews(gpu->dev.Get(), nv12.Get(), y, uv)) {
                logf("decoder: textura NV12 falhou");
                return -1;
            }
            texW = d.Width; texH = d.Height;
        }
        gpu->ctx->CopySubresourceRegion(nv12.Get(), 0, 0, 0, 0, tex.Get(), sub, nullptr);
        cropU = (float)dispW / texW;
        cropV = (float)dispH / texH;
    } else {
        // System-memory frame (software decoder): upload Y and UV planes separately.
        BYTE* p = nullptr;
        LONG pitch = 0;
        ComPtr<IMF2DBuffer> b2;
        bool locked2d = SUCCEEDED(b.As(&b2)) && SUCCEEDED(b2->Lock2D(&p, &pitch));
        DWORD len = 0;
        if (!locked2d) {
            if (FAILED(b->Lock(&p, nullptr, &len))) return 0;
            pitch = stride;
        }
        if (pitch > 0 && codedW > 0 && codedH > 0) {
            if (!swY || texW != (UINT)codedW || texH != (UINT)codedH) {
                D3D11_TEXTURE2D_DESC nd{};
                nd.Width = codedW; nd.Height = codedH; nd.MipLevels = 1; nd.ArraySize = 1;
                nd.Format = DXGI_FORMAT_R8_UNORM; nd.SampleDesc.Count = 1; nd.Usage = D3D11_USAGE_DEFAULT;
                nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                swY.Reset(); swUV.Reset(); y.Reset(); uv.Reset();
                gpu->dev->CreateTexture2D(&nd, nullptr, &swY);
                nd.Width = codedW / 2; nd.Height = codedH / 2; nd.Format = DXGI_FORMAT_R8G8_UNORM;
                gpu->dev->CreateTexture2D(&nd, nullptr, &swUV);
                if (swY) gpu->dev->CreateShaderResourceView(swY.Get(), nullptr, &y);
                if (swUV) gpu->dev->CreateShaderResourceView(swUV.Get(), nullptr, &uv);
                texW = codedW; texH = codedH;
            }
            if (swY && swUV) {
                gpu->ctx->UpdateSubresource(swY.Get(), 0, nullptr, p, (UINT)pitch, 0);
                gpu->ctx->UpdateSubresource(swUV.Get(), 0, nullptr, p + (size_t)pitch * codedH, (UINT)pitch, 0);
            }
            cropU = (float)dispW / texW;
            cropV = (float)dispH / texH;
        }
        if (locked2d) b2->Unlock2D(); else b->Unlock();
    }
    cur = ts / 1e7 - tsOffset;
    curDur = dur > 0 ? dur / 1e7 : frameDur;
    have = true;
    framesDecoded++;
    return 1;
}

void VideoDecoder::seek(double t) {
    PROPVARIANT v;
    PropVariantInit(&v);
    v.vt = VT_I8;
    v.hVal.QuadPart = (LONGLONG)((std::max(0.0, t) + tsOffset) * 1e7);
    rd->SetCurrentPosition(GUID_NULL, v);
    PropVariantClear(&v);
    eos = false;
    seeks++;
}

// ---------------------------------------------------------------- MediaStore

bool MediaStore::init(Gpu& g, std::string& err) {
    gpu = &g;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL))) { err = "MFStartup falhou"; return false; }
    // Keep a process-wide MTA alive so worker threads (decoder prefetch) can use MF without CoInitialize.
    CO_MTA_USAGE_COOKIE cookie;
    CoIncrementMTAUsage(&cookie);
    if (g.hwVideo && SUCCEEDED(MFCreateDXGIDeviceManager(&token, &mgr))) {
        if (FAILED(mgr->ResetDevice(g.dev.Get(), token))) { mgr->Release(); mgr = nullptr; }
    }
    logf("Media Foundation ok, DXVA manager: %s", mgr ? "sim" : "nao");
    return true;
}

void MediaStore::shutdown() {
    stopWorkers();
    if (mgr) { mgr->Release(); mgr = nullptr; }
    MFShutdown();
}

// ---------------------------------------------------------------- copy of a frame (backwards playback)

bool VideoDecoder::copyInto(FrameSlot& f) {
    if (!y || !uv) return false;
    ComPtr<ID3D11Resource> ra, rb;
    y->GetResource(&ra);
    uv->GetResource(&rb);
    bool shared = ra.Get() == rb.Get();
    if (!f.a) {   // first use of this slot: same textures and views as the decoder's
        auto clone = [&](ID3D11Resource* r, ComPtr<ID3D11Texture2D>& out) {
            ComPtr<ID3D11Texture2D> t;
            if (FAILED(r->QueryInterface(IID_PPV_ARGS(&t)))) return false;
            D3D11_TEXTURE2D_DESC desc;
            t->GetDesc(&desc);
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = 0; desc.CPUAccessFlags = 0; desc.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(gpu->dev->CreateTexture2D(&desc, nullptr, &out))) return false;
            f.bytes += (size_t)desc.Width * desc.Height * (desc.Format == DXGI_FORMAT_NV12 ? 3 : 4) / (desc.Format == DXGI_FORMAT_NV12 ? 2 : 1);
            return true;
        };
        if (!clone(ra.Get(), f.a)) return false;
        if (!shared && !clone(rb.Get(), f.b)) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC vy, vuv;
        y->GetDesc(&vy);
        uv->GetDesc(&vuv);
        if (FAILED(gpu->dev->CreateShaderResourceView(f.a.Get(), &vy, &f.sy))) return false;
        if (FAILED(gpu->dev->CreateShaderResourceView(shared ? f.a.Get() : f.b.Get(), &vuv, &f.suv))) return false;
    }
    gpu->ctx->CopyResource(f.a.Get(), ra.Get());
    if (!shared) gpu->ctx->CopyResource(f.b.Get(), rb.Get());
    f.t = position();
    return true;
}

// ---------------------------------------------------------------- probe

bool probeMedia(const std::wstring& path, Media& m, std::string& err) {
    ComPtr<IMFSourceReader> rd;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &rd))) {
        err = "formato não suportado pelo Windows";
        return false;
    }
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &v)) && v.vt == VT_UI8)
        m.duration = v.uhVal.QuadPart / 1e7;
    PropVariantClear(&v);
    ComPtr<IMFMediaType> vt, at;
    if (SUCCEEDED(rd->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &vt))) {
        GUID sub{};
        vt->GetGUID(MF_MT_SUBTYPE, &sub);
        // Cover art in audio files shows up as a 1-frame MJPG/PNG "video" stream: ignore it.
        if (sub != MFVideoFormat_MJPG) {
            m.hasVideo = true;
            UINT32 w = 0, h = 0, n = 0, d = 0;
            MFGetAttributeSize(vt.Get(), MF_MT_FRAME_SIZE, &w, &h);
            m.width = (int)w; m.height = (int)h;
            MFVideoArea area{};
            UINT32 sz = 0;
            if (SUCCEEDED(vt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof(area), &sz)) &&
                area.Area.cx > 0 && area.Area.cy > 0) {
                m.width = area.Area.cx; m.height = area.Area.cy;
            }
            if (SUCCEEDED(MFGetAttributeRatio(vt.Get(), MF_MT_FRAME_RATE, &n, &d)) && n && d) m.fps = (double)n / d;
        }
    }
    m.hasAudio = SUCCEEDED(rd->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &at));
    if (!m.hasVideo && !m.hasAudio) { err = "sem trilhas de vídeo ou áudio"; return false; }
    m.kind = m.hasVideo ? MediaKind::Video : MediaKind::Audio;
    if (m.hasVideo && m.fps <= 0) m.fps = 30;
    return true;
}

// ---------------------------------------------------------------- audio

// Decodes the first audio stream straight into the disk cache (AudioSink), so even a long recording never
// sits whole in RAM.
void decodeAudioThread(Media* m, std::atomic<bool>* quit) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    double t0 = nowSec();
    auto fail = [&](const char* why) {
        logf("audio %s: %s", m->name.c_str(), why);
        m->audioState.store(-1);
        CoUninitialize();
    };
    ComPtr<IMFSourceReader> rd;
    if (FAILED(MFCreateSourceReaderFromURL(m->path.c_str(), nullptr, &rd))) return fail("abrir");
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    ComPtr<IMFMediaType> t;
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    if (FAILED(rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, t.Get())))
        return fail("tipo float");
    ComPtr<IMFMediaType> cur;
    rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur);
    UINT32 rate = MFGetAttributeUINT32(cur.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    UINT32 ch = MFGetAttributeUINT32(cur.Get(), MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (ch == 0 || rate == 0) return fail("formato");
    AudioSink sink((int)rate, (int)ch, m->id);
    if (!sink.ok()) return fail("arquivo temporario");
    LONGLONG firstTs = -1;
    while (!quit->load()) {
        DWORD idx, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> smp;
        if (FAILED(rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &idx, &flags, &ts, &smp))) break;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!smp) continue;
        if (firstTs < 0) {
            firstTs = ts;
            // Stream starting late (common in MP4): pad with silence so audio stays in sync.
            if (ts > 0) sink.silence(ts / 1e7);
        }
        ComPtr<IMFMediaBuffer> b;
        if (FAILED(smp->ConvertToContiguousBuffer(&b))) continue;
        BYTE* p = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(b->Lock(&p, nullptr, &len))) {
            sink.feed((const float*)p, len / sizeof(float) / ch);
            b->Unlock();
        }
    }
    if (quit->load()) return fail("cancelado");
    if (!sink.finish(*m, t0)) return fail("escrever o cache de audio");
    CoUninitialize();
}
