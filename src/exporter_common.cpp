// Export helpers shared by both backends: the size estimate and the proxy maker.
#include "exporter.h"

// ---------------------------------------------------------------- SizeEstimator

void SizeEstimator::update(const Project& p, uint64_t h, double budgetSec) {
    if (h != hash) {   // project changed: show "calculando" and restart once edits pause for a moment
        hash = h;
        dirty = true;
        due = nowSec() + 0.4;
        mb = -1;
        if (ex.active) ex.cancel();   // ignored while finalizing; finish() then sees a stale hash
    }
    if (opening.valid()) {   // encoder still being created on the worker
        if (opening.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
        std::string err = opening.get();
        if (!err.empty()) { logf("estimativa de tamanho falhou: %s", err.c_str()); eng.reset(); return; }
        if (runHash != hash) { ex.cancel(); eng.reset(); return; }   // project changed while opening
    }
    if (ex.active) {
        ex.step(budgetSec);
        if (!ex.active) finish();
        return;
    }
    if (dirty && nowSec() >= due) start(p);
}

void SizeEstimator::start(const Project& p) {
    dirty = false;
    runHash = hash;
    dur = p.duration();
    mb = -1;
    if (dur <= 0) return;
    if (tmp.empty()) tmp = plat::tempDir() + L"corte_estimativa_" + std::to_wstring(plat::pid()) + L".mp4";
    // 8 one-second samples at even spacing (the encoder puts a keyframe every second, so each sample
    // carries its share of keyframes); a short timeline is encoded whole.
    int segFrames = std::max(1, (int)std::lround(p.fps));
    int totalFrames = (int)std::ceil(dur * p.fps - 1e-6);
    ex.sampleTimes.clear();
    if (totalFrames <= kSegments * segFrames) {
        for (int i = 0; i < totalFrames; i++) ex.sampleTimes.push_back(i / p.fps);
    } else {
        for (int k = 0; k < kSegments; k++) {
            double mid = (k + 0.5) * dur / kSegments;
            int f0 = std::clamp((int)std::lround(mid * p.fps) - segFrames / 2, 0, totalFrames - segFrames);
            for (int i = 0; i < segFrames; i++) ex.sampleTimes.push_back((f0 + i) / p.fps);
        }
    }
    sampledSec = ex.sampleTimes.size() / p.fps;
    runStart = nowSec();
    eng.prefetch(p, ex.sampleTimes[0], 0.1);   // open the first sample's decoders in the background too
    // Creating the sink writer + hardware encoder takes ~190 ms: do it off the UI thread. It only touches
    // the device (thread-safe) and MF, never our immediate-context state.
    opening = std::async(std::launch::async, [this, p]() -> std::string {
        std::string err;
        return ex.begin(*gpu, eng, p, tmp, err) ? std::string() : (err.empty() ? std::string("?") : err);
    });
}

void SizeEstimator::finish() {
    bool fresh = runHash == hash && ex.done;
    plat::removeFile(tmp);
    eng.reset();   // frees the sample decoders
    if (!fresh) return;   // the project changed meanwhile: dirty is set, update() starts over
    // ex.avgMbps = video bitrate of the samples; audio is AAC at 192 kbps
    double bytes = (ex.avgMbps * 1e6 / 8 + 24000) * dur;
    mb = bytes / (1024.0 * 1024.0);
    lastRunSec = nowSec() - runStart;
    logf("estimativa: ~%.1f MB (%.1f s de amostra, %.1f Mbps de video, em %.2f s)", mb, sampledSec, ex.avgMbps, lastRunSec);
}

void SizeEstimator::pause() {
    if (opening.valid()) { opening.wait(); opening.get(); }
    if (ex.active && !ex.finalizing) {
        ex.cancel();
        eng.reset();
        dirty = true;
    }
}

void SizeEstimator::shutdown() {
    if (opening.valid()) { opening.wait(); opening.get(); }
    ex.cancel();
    while (ex.finalizing) { ex.step(0); Sleep(5); }
    if (!tmp.empty()) plat::removeFile(tmp);
    eng.reset();
}

// ---------------------------------------------------------------- proxies

void ProxyMaker::init(Gpu& g, MediaStore& s, const std::wstring& folder) {
    gpu = &g; store = &s;
    eng.init(g, s);
    dir = folder;
    if (dir.empty()) return;
    plat::makeDir(dir);
    // forget proxies nobody opened for 30 days (and half-made ones from a crash)
    double now = (double)std::chrono::duration_cast<std::chrono::seconds>(
                     std::chrono::system_clock::now().time_since_epoch()).count();
    for (auto& f : plat::list(dir, L".mp4")) {
        double days = (now - f.mtime) / 86400;
        bool part = f.name.find(L".part.") != std::wstring::npos;
        if (days > 30 || part) plat::removeFile(dir + plat::kSep + f.name);
    }
}

bool ProxyMaker::wants(const Media& m, int mode) {
    if (m.kind != MediaKind::Video || !m.hasVideo || m.duration <= 0) return false;
    if (mode == 2) return m.width > 960 || m.height > 540;
    if (mode == 1) return (long long)m.width * m.height > 2560LL * 1440;
    return false;
}

std::wstring ProxyMaker::pathFor(const Media& m) const {
    long long size = plat::fileSize(m.path);
    double mt = plat::mtime(m.path);
    std::wstring key = m.path;
    for (auto& ch : key) ch = (wchar_t)towlower(ch);
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](const void* p, size_t n) { for (size_t i = 0; i < n; i++) { h ^= ((const uint8_t*)p)[i]; h *= 1099511628211ull; } };
    mix(key.data(), key.size() * sizeof(wchar_t));
    mix(&size, sizeof size); mix(&mt, sizeof mt);
    char name[32];
    snprintf(name, sizeof name, "%016llx.mp4", (unsigned long long)h);
    return dir + plat::kSep + widen(name);
}

void ProxyMaker::update(int mode, double budgetSec) {
    if (dir.empty()) return;
    if (opening.valid()) {
        if (opening.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
        std::string err = opening.get();
        if (!err.empty()) {
            logf("proxy falhou: %s", err.c_str());
            if (Media* m = store->get(cur)) m->proxyState = -1;
            eng.reset();
            cur = 0;
            return;
        }
    }
    if (ex.active) {
        ex.step(budgetSec);
        if (Media* m = store->get(cur)) m->proxyProgress = ex.total ? (float)ex.frame / ex.total : 0;
        if (!ex.active) finish();
        return;
    }
    for (auto& up : store->items) {
        Media& m = *up;
        if (m.proxyState != 0 || m.kind != MediaKind::Video || !m.hasVideo) continue;
        std::wstring pth = pathFor(m);
        if (plat::exists(pth)) {   // made before: just use it
            m.proxyPath = pth;
            m.proxyState = 2;
            plat::touch(pth);   // the 30-day cleanup counts from the last use
            continue;
        }
        if (!wants(m, mode)) continue;
        start(m);
        return;
    }
}

void ProxyMaker::start(Media& m) {
    out = pathFor(m);
    tmp = out.substr(0, out.size() - 4) + L".part.mp4";
    Project q;
    double s = std::min(1.0, std::min(960.0 / m.width, 540.0 / m.height));
    q.width = std::max(2, (int)std::lround(m.width * s) & ~1);
    q.height = std::max(2, (int)std::lround(m.height * s) & ~1);
    q.fps = m.fps > 1 ? std::round(m.fps * 1000) / 1000 : 30;
    q.formatLocked = true;
    int id = edit::addClip(q, m, 0, 0);
    if (Clip* c = q.find(id)) c->streams = kVideo;
    ex.noAudio = true;
    ex.gopFrames = std::max(1, (int)std::lround(q.fps / 4));
    ex.qualityTarget = 70;
    cur = m.id;
    m.proxyState = 1;
    m.proxyProgress = 0;
    logf("proxy de %s: %dx%d, keyframe a cada %d frames", m.name.c_str(), q.width, q.height, ex.gopFrames);
    eng.prefetch(q, -0.01, 0.1);   // the source's decoder opens in the background too, not on the first frame
    opening = std::async(std::launch::async, [this, q]() -> std::string {
        std::string err;
        return ex.begin(*gpu, eng, q, tmp, err) ? std::string() : (err.empty() ? std::string("?") : err);
    });
}

void ProxyMaker::finish() {
    Media* m = store->get(cur);
    eng.reset();
    if (ex.done && plat::renameReplace(tmp, out)) {
        if (m) {
            m->proxyPath = out;
            m->proxyState = 2;
            finished = m->name;
            logf("proxy pronto: %s em %.1f s", m->name.c_str(), ex.elapsed);
        }
    } else {
        plat::removeFile(tmp);
        if (m) m->proxyState = ex.failed ? -1 : 0;
    }
    cur = 0;
}

void ProxyMaker::pause() {
    if (opening.valid()) { opening.wait(); opening.get(); }
    if (ex.active && !ex.finalizing) {
        ex.cancel();
        plat::removeFile(tmp);
        if (Media* m = store->get(cur)) m->proxyState = 0;
        eng.reset();
        cur = 0;
    }
}

void ProxyMaker::shutdown() {
    if (opening.valid()) { opening.wait(); opening.get(); }
    ex.cancel();
    while (ex.finalizing) { ex.step(0); Sleep(5); }
    if (!tmp.empty() && cur) plat::removeFile(tmp);
    eng.reset();
    cur = 0;
}
