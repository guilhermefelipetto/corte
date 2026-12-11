// Media handling shared by both backends: the store, thumbnails, filmstrips, the audio disk cache, and the
// decoder's seek-or-decode-forward policy. Backend parts live in win/media_mf.cpp and sdl/media_ff.cpp.
#include "media.h"

static std::vector<std::unique_ptr<Media>> gGraveyard;   // removed media whose audio thread may still run

// ---------------------------------------------------------------- VideoDecoder (policy)

bool VideoDecoder::covers(double t) const {
    const double eps = 1e-4;
    if (!have) return false;
    if (t >= cur - eps && t < cur + curDur - eps) return true;
    return eos && t >= cur;
}

bool VideoDecoder::frameAt(double t, double deadline) {
    lastUse = nowSec();
    if (!isOpen()) return false;
    const double eps = 1e-4;
    if (covers(t)) { seekTarget = -1; return true; }
    // Decode forward instead of seeking when the target is a little ahead, or when we are still on the
    // way from the keyframe of an earlier (interrupted) seek and the new target is past where we are.
    bool forward = have && !eos && t > cur && (t - cur < 1.0 || (seekTarget >= 0 && t <= seekTarget + 1.0));
    if (!forward) {
        seek(t);
        seekTarget = t;
    }
    int guard = 0;
    while (guard++ < 4000) {
        int r = readOne();
        if (r < 0) break;
        if (r == 1 && cur + curDur > t + eps) break;
        if (deadline > 0 && r == 1 && nowSec() > deadline) return have;   // resume next call
    }
    seekTarget = -1;
    return have;
}

// ---------------------------------------------------------------- MediaStore

Media* MediaStore::get(int id) {
    for (auto& m : items) if (m->id == id) return m.get();
    return nullptr;
}

void MediaStore::remove(int id) {
    for (size_t i = 0; i < items.size(); i++)
        if (items[i]->id == id) {
            gGraveyard.push_back(std::move(items[i]));
            items.erase(items.begin() + i);
            return;
        }
}

bool MediaStore::busy() const {
    for (auto& m : items) if (m->audioState.load() == 0) return true;
    return false;
}

void MediaStore::stopWorkers() {
    quit = true;
    for (auto& t : workers) if (t.joinable()) t.join();
    workers.clear();
    items.clear();
    gGraveyard.clear();
}

// ---------------------------------------------------------------- audio cache

#ifdef _WIN32
AudioCache::~AudioCache() {
    if (data) UnmapViewOfFile(data);
    if (map) CloseHandle(map);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);   // FILE_FLAG_DELETE_ON_CLOSE removes it
}

AudioCacheWriter::AudioCacheWriter(const wchar_t* tag) {
    static std::atomic<int> seq{0};
    std::wstring path = plat::tempDir() + L"corte_audio_" + std::to_wstring(plat::pid()) + L"_" + std::to_wstring(seq++) +
                        L"_" + tag + L".pcm";
    // TEMPORARY: keep it in the file cache when RAM allows; DELETE_ON_CLOSE: gone with us, even after a crash
    file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    buf.reserve(1 << 17);
}

AudioCacheWriter::~AudioCacheWriter() {
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
}

bool AudioCacheWriter::ok() const { return file != INVALID_HANDLE_VALUE; }

void AudioCacheWriter::flush() {
    if (buf.empty() || failed || file == INVALID_HANDLE_VALUE) { buf.clear(); return; }
    DWORD wrote = 0, bytes = (DWORD)(buf.size() * sizeof(int16_t));
    if (!WriteFile(file, buf.data(), bytes, &wrote, nullptr) || wrote != bytes) failed = true;
    buf.clear();
}

std::unique_ptr<AudioCache> AudioCacheWriter::finish() {
    flush();
    if (file == INVALID_HANDLE_VALUE || failed) return nullptr;
    auto c = std::make_unique<AudioCache>();
    c->file = file;
    file = INVALID_HANDLE_VALUE;
    c->frames = count;
    if (count == 0) return c;
    c->map = CreateFileMappingW(c->file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!c->map) return nullptr;
    c->data = (const int16_t*)MapViewOfFile(c->map, FILE_MAP_READ, 0, 0, 0);
    if (!c->data) return nullptr;
    return c;
}
#endif
#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

AudioCache::~AudioCache() {
    if (data) munmap((void*)data, bytes);
    if (fd >= 0) close(fd);   // the file was unlinked right after creation: this frees it
}

AudioCacheWriter::AudioCacheWriter(const wchar_t* tag) {
    static std::atomic<int> seq{0};
    std::string path = narrow(plat::tempDir()) + "corte_audio_" + std::to_string(plat::pid()) + "_" +
                       std::to_string(seq++) + "_" + narrow(tag) + ".pcm";
    fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) unlink(path.c_str());   // gone from the folder now, freed when closed (or if we crash)
    buf.reserve(1 << 17);
}

AudioCacheWriter::~AudioCacheWriter() {
    if (fd >= 0) close(fd);
}

bool AudioCacheWriter::ok() const { return fd >= 0; }

void AudioCacheWriter::flush() {
    if (buf.empty() || failed || fd < 0) { buf.clear(); return; }
    const char* p = (const char*)buf.data();
    size_t left = buf.size() * sizeof(int16_t);
    while (left) {
        ssize_t n = write(fd, p, left);
        if (n <= 0) { failed = true; break; }
        p += n; left -= (size_t)n;
    }
    buf.clear();
}

std::unique_ptr<AudioCache> AudioCacheWriter::finish() {
    flush();
    if (fd < 0 || failed) return nullptr;
    auto c = std::make_unique<AudioCache>();
    c->fd = fd;
    fd = -1;
    c->frames = count;
    if (count == 0) return c;
    c->bytes = count * 4;
    void* p = mmap(nullptr, c->bytes, PROT_READ, MAP_SHARED, c->fd, 0);
    if (p == MAP_FAILED) return nullptr;
    c->data = (const int16_t*)p;
    return c;
}
#endif

void AudioCacheWriter::put(float l, float r) {
    auto q = [](float x) { return (int16_t)std::lround(clampv(x, -1.f, 1.f) * 32767.f); };
    buf.push_back(q(l));
    buf.push_back(q(r));
    count++;
    if (buf.size() >= (1 << 17)) flush();
}

// ---------------------------------------------------------------- audio sink

AudioSink::AudioSink(int rate_, int channels, int mediaId)
    : w(std::to_wstring(mediaId).c_str()), rate(rate_), ch(channels), step((double)rate_ / kRate) {}

void AudioSink::emit(float l, float r) {
    w.put(l, r);
    peak = std::max(peak, std::max(fabsf(l), fabsf(r)));
    if (++inPeak == kPeakFrames) { peaks.push_back(std::min(1.f, peak)); peak = 0; inPeak = 0; }
}

// Linear resampling to 48 kHz of what has arrived; keeps the frames the next output still needs.
void AudioSink::produce(bool last) {
    size_t avail = base + in.size() / 2;
    for (;;) {
        double src = outIdx * step;
        size_t i0 = (size_t)src;
        if (i0 + 1 >= avail && !(last && i0 < avail)) break;
        size_t i1 = std::min(i0 + 1, avail - 1);
        float fr = (float)(src - i0);
        const float* a = &in[(i0 - base) * 2];
        const float* b = &in[(i1 - base) * 2];
        emit(a[0] + (b[0] - a[0]) * fr, a[1] + (b[1] - a[1]) * fr);
        outIdx++;
    }
    size_t keep = std::min((size_t)(outIdx * step), avail);
    if (keep > base) {
        in.erase(in.begin(), in.begin() + (keep - base) * 2);
        base = keep;
    }
}

void AudioSink::silence(double seconds) {
    size_t n = (size_t)(seconds * rate);
    in.resize(in.size() + n * 2, 0.f);
    inTotal += n;
    produce(false);
}

void AudioSink::feed(const float* f, size_t n) {
    for (size_t i = 0; i < n; i++, f += ch) {
        float l, r;
        if (ch == 1) { l = r = f[0]; }
        else {
            l = f[0]; r = f[1];
            if (ch >= 3) { l += 0.7071f * f[2]; r += 0.7071f * f[2]; }
            if (ch >= 6) { l += 0.7071f * f[4]; r += 0.7071f * f[5]; }
        }
        in.push_back(l);
        in.push_back(r);
    }
    inTotal += n;
    produce(false);
}

bool AudioSink::finish(Media& m, double t0) {
    // same length as the old in-memory version: floor(inFrames * 48000 / rate)
    size_t want = (size_t)((double)inTotal * kRate / rate);
    if (!in.empty()) produce(true);
    while (outIdx < want) { emit(0, 0); outIdx++; }
    if (inPeak) peaks.push_back(std::min(1.f, peak));
    size_t frames = w.frames();
    auto cache = w.finish();
    if (!cache) return false;
    m.pcm = std::move(cache);
    m.peaks = std::move(peaks);
    m.audioState.store(1);
    logf("audio %s: %d Hz %d ch -> %.2f s em %.0f ms (cache em disco %.1f MB)", m.name.c_str(), rate, ch,
         frames / (double)kRate, (nowSec() - t0) * 1000, frames * 4 / 1048576.0);
    return true;
}

void FilmstripMaker::startJob(Media& m, double t) {
    VideoDecoder* d = dec.get();
    Gpu* g = gpu;
    IMFDXGIDeviceManager* mgr = store->manager();
    std::wstring path = m.path;
    bool open = d->position() >= 0 || d->framesDecoded > 0;
    job = std::async(std::launch::async, [d, g, mgr, path, t, open]() {
        if (!open) {
            std::string err;
            if (!d->open(*g, mgr, path, err)) return false;
        }
        return d->frameAt(t);
    });
}

void FilmstripMaker::update(const std::vector<int>& mediaIds, double budgetSec) {
    double until = nowSec() + budgetSec;
    while (nowSec() < until) {
        if (job.valid()) {
            if (job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            bool ok = job.get();
            Media* m = store->get(cur);
            if (!m) { dec.reset(); cur = 0; continue; }
            if (ok) {
                RenderTarget rt;
                if (!rt.ensure(*gpu, kTileW, kTileH)) ok = false;
                else {
                    gpu->clear(rt, 0, 0, 0);
                    LayerParams lp;
                    float sc = std::min((float)kTileW / std::max(1, m->width), (float)kTileH / std::max(1, m->height));
                    float w = m->width * sc, h = m->height * sc;
                    lp.x0 = (kTileW - w) / 2; lp.y0 = (kTileH - h) / 2; lp.x1 = lp.x0 + w; lp.y1 = lp.y0 + h;
                    lp.mode = 0;
                    lp.u1 = dec->cropU; lp.v1 = dec->cropV;
                    lp.bt601 = dec->bt601; lp.fullRange = dec->fullRange;
                    gpu->drawLayer(rt, dec->srvY(), dec->srvUV(), lp);
                    gpu->unbind();
                    m->strip.push_back(rt.view);
                }
            }
            double next = m->strip.size() * m->stripStep;
            if (!ok || next > m->duration - 0.5 / std::max(1.0, m->fps)) {
                m->stripDone = true;
                logf("filmstrip %s: %zu quadros (1 a cada %.2f s)", m->name.c_str(), m->strip.size(), m->stripStep);
                dec.reset();
                cur = 0;
                continue;
            }
            startJob(*m, next);
            return;
        }
        // next media that needs one
        Media* m = nullptr;
        for (int id : mediaIds) {
            Media* x = store->get(id);
            if (x && x->kind == MediaKind::Video && x->hasVideo && !x->stripDone && x->duration > 0) { m = x; break; }
        }
        if (!m) return;
        cur = m->id;
        m->strip.clear();
        // about 150 tiles at most, never closer than half a second
        m->stripStep = std::max(0.5, m->duration / 150);
        dec = std::make_unique<VideoDecoder>();
        startJob(*m, 0);
        return;
    }
}

void FilmstripMaker::shutdown() {
    if (job.valid()) job.wait();
    job = {};
    dec.reset();
    cur = 0;
}

bool MediaStore::makeThumb(Media& m) {
    const int TW = 160, TH = 90;
    RenderTarget rt;
    if (!rt.ensure(*gpu, TW, TH)) return false;
    gpu->clear(rt, 0, 0, 0);
    LayerParams lp;
    float s = std::min((float)TW / std::max(1, m.width), (float)TH / std::max(1, m.height));
    float w = m.width * s, h = m.height * s;
    lp.x0 = (TW - w) / 2; lp.y0 = (TH - h) / 2; lp.x1 = lp.x0 + w; lp.y1 = lp.y0 + h;
    if (m.kind == MediaKind::Image) {
        lp.mode = 1;
        gpu->drawLayer(rt, raw(m.image), nullptr, lp);
    } else {
        VideoDecoder dec;
        std::string err;
        if (!dec.open(*gpu, mgr, m.path, err)) return false;
        dec.frameAt(std::min(1.0, m.duration * 0.1));
        lp.mode = 0;
        lp.u1 = dec.cropU; lp.v1 = dec.cropV;
        lp.bt601 = dec.bt601; lp.fullRange = dec.fullRange;
        gpu->drawLayer(rt, dec.srvY(), dec.srvUV(), lp);
    }
    gpu->unbind();
    m.thumb = rt.view;
    m.thumbW = TW; m.thumbH = TH;
    return true;
}

Media* MediaStore::import(const std::wstring& path, std::string& err, int forceId) {
    double t0 = nowSec();
    auto m = std::make_unique<Media>();
    m->path = path;
    m->name = fileNameOf(path);
    std::string ext = lowerExt(path);
    static const char* imgExt[] = {"png", "jpg", "jpeg", "bmp", "gif", "tif", "tiff", "webp", "heic"};
    bool isImage = false;
    for (auto e : imgExt) if (ext == e) isImage = true;

    if (isImage) {
        if (!gpu->loadImage(path, m->image, m->width, m->height, err)) return nullptr;
        m->kind = MediaKind::Image;
        m->hasVideo = true;
    } else {
        if (!probeMedia(path, *m, err)) return nullptr;
    }
    m->id = forceId > 0 ? forceId : nextId;
    nextId = std::max(nextId, m->id + 1);
    if (m->hasVideo && !makeThumb(*m)) {
        if (m->kind == MediaKind::Video && !m->hasAudio) { err = "não consegui decodificar o vídeo"; return nullptr; }
        logf("miniatura falhou: %s", m->name.c_str());
        if (m->kind == MediaKind::Video) { m->hasVideo = false; m->kind = MediaKind::Audio; }
    }
    Media* raw = m.get();
    items.push_back(std::move(m));
    if (raw->hasAudio) {
        raw->audioState.store(0);
        workers.emplace_back(decodeAudioThread, raw, &quit);
    }
    logf("importado #%d %s: %dx%d %.3f fps %.2f s video=%d audio=%d (%.0f ms)", raw->id, raw->name.c_str(), raw->width,
         raw->height, raw->fps, raw->duration, raw->hasVideo, raw->hasAudio, (nowSec() - t0) * 1000);
    return raw;
}
