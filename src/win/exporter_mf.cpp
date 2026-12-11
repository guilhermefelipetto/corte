#include "../exporter.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <codecapi.h>
#include <strmif.h>
#include <numeric>

Exporter::~Exporter() {
    if (finalizeJob.valid()) finalizeJob.wait();
    release();
}

void Exporter::release() {
    codec.Reset();
    if (sw) { sw->Release(); sw = nullptr; }
    slots.clear();
}

static bool stage(ID3D11Device* dev, RenderTarget& rt, ComPtr<ID3D11Texture2D>& st) {
    D3D11_TEXTURE2D_DESC d;
    rt.tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &st));
}

bool Exporter::begin(Gpu& g, Engine& e, const Project& p, const std::wstring& outPath, std::string& err, double rangeEnd) {
    release();
    gpu = &g; eng = &e; proj = p; path = outPath;
    if (finalizeJob.valid()) finalizeJob.wait();
    active = failed = done = finalizing = false;
    frame = 0; audioWritten = 0;
    tDecode = tReadback = tCopy = tWrite = tAudio = 0; error.clear();
    if (proj.width % 2) proj.width--;
    if (proj.height % 2) proj.height--;
    double dur = rangeEnd > 0 ? rangeEnd : proj.duration();
    total = sampleTimes.empty() ? (int)std::ceil(dur * proj.fps - 1e-6) : (int)sampleTimes.size();
    if (total <= 0) { err = "timeline vazia"; return false; }
    const int W = proj.width, H = proj.height;
    if (!yRT.ensure(g, W, H, PixFmt::R8) || !uvRT.ensure(g, W / 2, H / 2, PixFmt::RG8) ||
        !stage(g.dev.Get(), yRT, yStage) || !stage(g.dev.Get(), uvRT, uvStage)) {
        err = "texturas de export falharam";
        return false;
    }

    UINT32 num = (UINT32)std::llround(proj.fps * 1000), den = 1000;
    UINT32 gg = std::gcd(num, den);
    num /= gg; den /= gg;
    // ~0.16 bits per pixel per frame: 1080p60 ~ 20 Mbps
    kbps = clampv((int)((double)W * H * proj.fps * 0.16 / 1000.0), 2000, 120000);
    capKbps = kbps * 3 / 2;   // ceiling for quality mode
    guardLogs = 0;
    avgMbps = 0;

    std::string e1;
    bool wantGpu = allowGpuInput && GetEnvironmentVariableA("CORTE_SYSMEM", nullptr, 0) == 0;
    if (!(wantGpu && openWriter(true, num, den, e1))) {
        if (wantGpu) logf("export: entrada direto da GPU indisponivel (%s), usando a RAM", e1.c_str());
        release();
        if (!openWriter(false, num, den, err)) { release(); return false; }
    }
    active = true;
    startedAt = nowSec();
    char rc[64];
    if (qualityMode) snprintf(rc, sizeof rc, "qualidade %d (teto %d kbps)", qualityTarget, capKbps);
    else snprintf(rc, sizeof rc, "%d kbps fixo", kbps);
    if (sampleTimes.empty())
        logf("export: %dx%d @ %.3f fps (%u/%u), %d frames, %s, frames %s -> %s", W, H, proj.fps, num, den, total, rc,
             gpuInput ? "direto da GPU" : "pela RAM", narrow(path).c_str());
    return true;
}

// Creates the sink writer. gpu_: the encoder takes our NV12 textures directly (no readback through RAM).
bool Exporter::openWriter(bool gpu_, unsigned num, unsigned den, std::string& err) {
    const int W = proj.width, H = proj.height;
    gpuInput = gpu_;
    IMFDXGIDeviceManager* mgr = eng->dxgiManager();
    if (gpuInput) {
        if (!mgr) { err = "sem DXGI manager"; return false; }
        UINT fs = 0;
        if (FAILED(gpu->dev->CheckFormatSupport(DXGI_FORMAT_NV12, &fs)) || !(fs & D3D11_FORMAT_SUPPORT_RENDER_TARGET)) {
            err = "GPU nao renderiza em NV12";
            return false;
        }
        if (!slotFree(newSlot())) { err = "textura NV12 de export falhou"; return false; }
    }
    ComPtr<IMFAttributes> a;
    MFCreateAttributes(&a, 3);
    a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (gpuInput) a->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, mgr);
    // Throttling stays ON: WriteSample waits when the encoder falls behind. With it off, frames were queued
    // raw in RAM (12 GB for 90 s of 1440p60), the bar hit 100% early and Finalize then froze for seconds.
    plat::removeFile(path);
    HRESULT hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, a.Get(), &sw);
    if (FAILED(hr)) { err = "não consegui criar o arquivo de saída"; return false; }

    ComPtr<IMFMediaType> vo, vi, ao, ai;
    MFCreateMediaType(&vo);
    vo->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vo->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    vo->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)kbps * 1000);
    vo->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    vo->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    MFSetAttributeSize(vo.Get(), MF_MT_FRAME_SIZE, W, H);
    MFSetAttributeRatio(vo.Get(), MF_MT_FRAME_RATE, num, den);
    MFSetAttributeRatio(vo.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(hr = sw->AddStream(vo.Get(), &vStream))) { err = "encoder H.264 recusou o formato"; return false; }

    MFCreateMediaType(&vi);
    vi->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vi->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    vi->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    vi->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)W);
    vi->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    vi->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    MFSetAttributeSize(vi.Get(), MF_MT_FRAME_SIZE, W, H);
    MFSetAttributeRatio(vi.Get(), MF_MT_FRAME_RATE, num, den);
    MFSetAttributeRatio(vi.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    ComPtr<IMFAttributes> encAttr;
    MFCreateAttributes(&encAttr, 2);
    // Fastest encoder preset. Measured on 90 s of 1440p60 (RTX 3090): +6% speed for -0.01 dB PSNR
    // (default is 33; it only takes effect when passed here, not via ICodecAPI after the fact).
    encAttr->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, 0);
    if (gopFrames > 0) encAttr->SetUINT32(CODECAPI_AVEncMPVGOPSize, (UINT32)gopFrames);
    // Constant quality instead of a fixed bitrate: each scene gets the bits it needs. Measured with VMAF on
    // his clips: Valorant gameplay at 80 = same quality as the old fixed 0.16 bpp and 9% smaller; KovaaK's
    // 12x smaller. Like QualityVsSpeed, this only takes effect when passed here.
    qualityMode = GetEnvironmentVariableA("CORTE_CBR", nullptr, 0) == 0;
    if (qualityMode) {
        encAttr->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality);
        encAttr->SetUINT32(CODECAPI_AVEncCommonQuality, (UINT32)qualityTarget);
    }
    hr = sw->SetInputMediaType(vStream, vi.Get(), encAttr.Get());
    if (FAILED(hr) && qualityMode) {   // encoder without a quality mode: back to the fixed bitrate
        logf("export: encoder recusou qualidade constante (hr=%08lx), usando bitrate fixo", (unsigned long)hr);
        qualityMode = false;
        encAttr->DeleteItem(CODECAPI_AVEncCommonRateControlMode);
        encAttr->DeleteItem(CODECAPI_AVEncCommonQuality);
        hr = sw->SetInputMediaType(vStream, vi.Get(), encAttr.Get());
    }
    if (FAILED(hr)) {
        err = "encoder não aceitou NV12 (hr=" + std::to_string((long)hr) + ")";
        return false;
    }

    if (!sampleTimes.empty() || noAudio) {   // size estimate / proxy: video only
        if (FAILED(sw->BeginWriting())) { err = "BeginWriting falhou"; return false; }
        goto started;
    }
    MFCreateMediaType(&ao);
    ao->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    ao->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    ao->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    ao->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
    ao->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    ao->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);   // 192 kbps
    if (FAILED(sw->AddStream(ao.Get(), &aStream))) { err = "encoder AAC recusou o formato"; return false; }
    MFCreateMediaType(&ai);
    ai->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    ai->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    ai->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    ai->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
    ai->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    ai->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    ai->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kRate * 4);
    if (FAILED(sw->SetInputMediaType(aStream, ai.Get(), nullptr))) { err = "encoder AAC não aceitou PCM"; return false; }

    if (FAILED(sw->BeginWriting())) { err = "BeginWriting falhou"; return false; }
started:
    quality = qualityMin = qualityTarget;
    guardBytes = guardSamples = 0;
    guardRate = 0;
    codec.Reset();
    if (qualityMode) {
        // Constant quality has no ceiling (full-screen noise hit 322 Mbps) and the encoder ignores
        // MaxBitRate in this mode, so rateGuard() lowers the quality live when a scene gets too heavy.
        ComPtr<ICodecAPI> c;
        if (SUCCEEDED(sw->GetServiceForStream(vStream, GUID_NULL, IID_PPV_ARGS(&c)))) codec = c;
        else logf("export: sem ICodecAPI, qualidade constante sem teto de bitrate");
    }
    return true;
}

// Runs every 30 frames in quality mode: measures the encoded bitrate since the last check and steps the
// quality down when it passes the ceiling (1.5x the old fixed bitrate), back up when the scene calms down.
void Exporter::rateGuard() {
    if (!codec) return;
    MF_SINK_WRITER_STATISTICS st{};
    st.cb = sizeof st;
    if (FAILED(sw->GetStatistics(vStream, &st))) return;
    unsigned long long dS = st.qwNumSamplesProcessed - guardSamples, dB = st.qwByteCountProcessed - guardBytes;
    if (dS < 15) return;
    guardSamples = st.qwNumSamplesProcessed;
    guardBytes = st.qwByteCountProcessed;
    double kb = dB * 8.0 / 1000.0 * proj.fps / dS;   // kbps over this window
    guardRate = guardRate > 0 ? 0.5 * guardRate + 0.5 * kb : kb;
    int q = quality;
    if (guardRate > capKbps) q = std::max(kQualityFloor, q - (guardRate > 2.0 * capKbps ? 20 : 10));
    else if (guardRate < 0.5 * capKbps && q < qualityTarget) q = std::min(qualityTarget, q + 5);
    if (q == quality) return;
    ComPtr<ICodecAPI> c;
    if (FAILED(codec.As(&c))) return;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = (ULONG)q;
    if (SUCCEEDED(c->SetValue(&CODECAPI_AVEncCommonQuality, &v))) {
        if (guardLogs++ < 8)
            logf("export: %.0f kbps (teto %d) no frame %d, qualidade %d -> %d", guardRate, capKbps, frame, quality, q);
        quality = q;
        qualityMin = std::min(qualityMin, q);
    }
}

Exporter::Slot* Exporter::newSlot() {
    if (slots.size() >= 16) return nullptr;
    auto sl = std::make_unique<Slot>();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = proj.width; d.Height = proj.height; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = DXGI_FORMAT_NV12; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(gpu->dev->CreateTexture2D(&d, nullptr, &sl->tex))) return nullptr;
    // NV12 render target views: an R8 view writes the luma plane, an R8G8 view the half-size chroma plane.
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rd.Format = DXGI_FORMAT_R8_UNORM;
    if (FAILED(gpu->dev->CreateRenderTargetView(sl->tex.Get(), &rd, &sl->y.rtv))) return nullptr;
    rd.Format = DXGI_FORMAT_R8G8_UNORM;
    if (FAILED(gpu->dev->CreateRenderTargetView(sl->tex.Get(), &rd, &sl->uv.rtv))) return nullptr;
    sl->y.w = proj.width; sl->y.h = proj.height;
    sl->uv.w = proj.width / 2; sl->uv.h = proj.height / 2;
    sl->tex->AddRef();
    sl->baseRef = sl->tex->Release();   // our ComPtr + the two views
    slots.push_back(std::move(sl));
    return slots.back().get();
}

// A texture is free again once the encoder has dropped the sample/buffer that referenced it.
bool Exporter::slotFree(Slot* s) const {
    if (!s) return false;
    s->tex->AddRef();
    return s->tex->Release() == s->baseRef;
}

Exporter::Slot* Exporter::freeSlot() {
    double t0 = nowSec();
    for (;;) {
        for (auto& s : slots) if (slotFree(s.get())) return s.get();
        if (Slot* s = newSlot()) return s;
        if (nowSec() - t0 > 5) return nullptr;
        std::this_thread::yield();
    }
}

bool Exporter::writeFrame(int i, bool rendered) {
    const int W = proj.width, H = proj.height;
    double t = i / proj.fps;
    double c0 = nowSec();
    if (!rendered) eng->render(proj, t);
    double c1 = nowSec();
    tDecode += c1 - c0;
    LONGLONG ts0 = std::llround(i * 1e7 / proj.fps), ts1 = std::llround((i + 1) * 1e7 / proj.fps);
    if (gpuInput) {
        Slot* sl = freeSlot();
        if (!sl) return false;
        double c2 = nowSec();
        tReadback += c2 - c1;   // here: waiting for a free texture
        gpu->toNV12(eng->comp, sl->y, sl->uv);
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), sl->tex.Get(), 0, FALSE, &buf))) return false;
        ComPtr<IMF2DBuffer> b2;
        DWORD len = 0;
        if (SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->GetContiguousLength(&len))) buf->SetCurrentLength(len);
        ComPtr<IMFSample> s;
        MFCreateSample(&s);
        s->AddBuffer(buf.Get());
        s->SetSampleTime(ts0);
        s->SetSampleDuration(ts1 - ts0);
        double c4 = nowSec();
        if (FAILED(sw->WriteSample(vStream, s.Get()))) return false;
        double c5 = nowSec();
        tWrite += c5 - c4;
        bool ok = writeAudioUntil((i + 1) / proj.fps);
        tAudio += nowSec() - c5;
        return ok;
    }
    gpu->toNV12(eng->comp, yRT, uvRT);
    gpu->ctx->CopyResource(yStage.Get(), yRT.tex.Get());
    gpu->ctx->CopyResource(uvStage.Get(), uvRT.tex.Get());

    ComPtr<IMFMediaBuffer> buf;
    DWORD size = (DWORD)W * H * 3 / 2;
    if (FAILED(MFCreateMemoryBuffer(size, &buf))) return false;
    BYTE* dst = nullptr;
    buf->Lock(&dst, nullptr, nullptr);
    D3D11_MAPPED_SUBRESOURCE m;
    double c2 = nowSec();
    bool okY = SUCCEEDED(gpu->ctx->Map(yStage.Get(), 0, D3D11_MAP_READ, 0, &m));
    double c3 = nowSec();
    tReadback += c3 - c1;
    if (okY) {
        for (int y = 0; y < H; y++) memcpy(dst + (size_t)y * W, (BYTE*)m.pData + (size_t)y * m.RowPitch, W);
        gpu->ctx->Unmap(yStage.Get(), 0);
    }
    BYTE* uvDst = dst + (size_t)W * H;
    if (SUCCEEDED(gpu->ctx->Map(uvStage.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        for (int y = 0; y < H / 2; y++) memcpy(uvDst + (size_t)y * W, (BYTE*)m.pData + (size_t)y * m.RowPitch, W);
        gpu->ctx->Unmap(uvStage.Get(), 0);
    }
    buf->Unlock();
    buf->SetCurrentLength(size);
    double c4 = nowSec();
    tCopy += c4 - c3;
    ComPtr<IMFSample> s;
    MFCreateSample(&s);
    s->AddBuffer(buf.Get());
    s->SetSampleTime(ts0);
    s->SetSampleDuration(ts1 - ts0);
    if (FAILED(sw->WriteSample(vStream, s.Get()))) return false;
    double c5 = nowSec();
    tWrite += c5 - c4;
    bool ok = writeAudioUntil((i + 1) / proj.fps);
    tAudio += nowSec() - c5;
    return ok;
}

bool Exporter::writeAudioUntil(double t) {
    if (!sampleTimes.empty() || noAudio) return true;
    long long target = std::llround(t * kRate);
    while (audioWritten < target) {
        int n = (int)std::min<long long>(4800, target - audioWritten);
        mixBuf.resize((size_t)n * 2);
        pcm16.resize((size_t)n * 2);
        eng->mix(proj, (double)audioWritten / kRate, n, mixBuf.data(), true);
        for (size_t k = 0; k < mixBuf.size(); k++)
            pcm16[k] = (int16_t)std::lround(clampv(mixBuf[k], -1.f, 1.f) * 32767.f);
        ComPtr<IMFMediaBuffer> buf;
        DWORD bytes = (DWORD)(pcm16.size() * 2);
        MFCreateMemoryBuffer(bytes, &buf);
        BYTE* dst = nullptr;
        buf->Lock(&dst, nullptr, nullptr);
        memcpy(dst, pcm16.data(), bytes);
        buf->Unlock();
        buf->SetCurrentLength(bytes);
        ComPtr<IMFSample> s;
        MFCreateSample(&s);
        s->AddBuffer(buf.Get());
        s->SetSampleTime(audioWritten * 10000000LL / kRate);
        s->SetSampleDuration((LONGLONG)n * 10000000LL / kRate);
        if (FAILED(sw->WriteSample(aStream, s.Get()))) return false;
        audioWritten += n;
    }
    return true;
}

bool Exporter::step(double budgetSec) {
    if (!active) return false;
    if (finalizing) {
        if (finalizeJob.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return true;
        HRESULT hr = finalizeJob.get();
        finalizing = false;
        active = false;
        release();
        elapsed = nowSec() - startedAt;
        if (FAILED(hr)) {
            error = "Finalize falhou";
            failed = true;
            return false;
        }
        done = true;
        long long fsz = plat::fileSize(path);
        if (fsz > 0) avgMbps = fsz * 8.0 / 1e6 / (total / proj.fps);
        std::string low = qualityMode && qualityMin < qualityTarget ? ", qualidade baixou ate " + std::to_string(qualityMin) : "";
        if (sampleTimes.empty()) logf("export ok: %d frames em %.2f s (%.0f fps); finalizar levou %.0f ms; arquivo com %.1f Mbps%s", total, elapsed,
             total / std::max(1e-6, elapsed), (nowSec() - sentAt) * 1000, avgMbps, low.c_str());
        logf("  por frame: decode+composicao %.2f ms, GPU->CPU %.2f ms, copia %.2f ms, encoder %.2f ms, audio %.2f ms",
             tDecode / total * 1000, tReadback / total * 1000, tCopy / total * 1000, tWrite / total * 1000,
             tAudio / total * 1000);
        return false;
    }
    double t0 = nowSec();
    while (frame < total) {
        // Size estimate: jumping to the next sample can need a long seek (keyframes every few seconds);
        // render like the paused preview does, which seeks on a worker, and come back next UI frame.
        bool sampling = !sampleTimes.empty();
        if (sampling && !eng->render(proj, sampleTimes[frame], true)) break;
        if (!writeFrame(frame, sampling)) {
            error = "falha ao codificar o frame " + std::to_string(frame);
            failed = true; active = false;
            release();
            return false;
        }
        frame++;
        if (qualityMode && frame % 30 == 0) rateGuard();
        if (nowSec() - t0 > budgetSec) break;
    }
    elapsed = nowSec() - startedAt;
    if (frame >= total) {
        // Draining the encoder and writing the MP4 index happens on a worker so the window stays alive.
        finalizing = true;
        sentAt = nowSec();
        IMFSinkWriter* w = sw;
        finalizeJob = std::async(std::launch::async, [w]() -> long { return (long)w->Finalize(); });
    }
    return true;
}

void Exporter::cancel() {
    if (!active || finalizing) return;
    active = false;
    release();
    plat::removeFile(path);
    if (sampleTimes.empty()) logf("export cancelado");
}

