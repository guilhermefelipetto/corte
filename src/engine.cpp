#include "engine.h"

void Engine::reset() {
    quiesce();
    for (auto& p : pending) if (p.fut.valid()) p.fut.wait();
    pending.clear();
    for (auto& st : stretches) if (st->fut.valid()) st->fut.wait();
    stretches.clear();
    revs.clear();
    pool.clear();
    failed.clear();
}

void Engine::quiesce() {
    for (auto& p : pool) {
        std::lock_guard<std::mutex> l(p.job->m);
        p.job->stop = true;
    }
    for (auto& p : pool) {
        if (p.job->fut.valid()) p.job->fut.wait();
        std::lock_guard<std::mutex> l(p.job->m);
        p.job->stop = false;
        p.job->running = false;
    }
}

// Decodes [x - (chunk-1) frames, x] forwards into ch (runs on the UI thread or on the worker).
void Engine::fillChunk(RevSource& rs, RevChunk& ch, double x) {
    const double eps = 1e-4;
    VideoDecoder* d = rs.d.get();
    double fd = d->frameDuration();
    double from = std::max(0.0, x - (kRevChunk - 1) * fd);
    ch.count = 0;
    if ((int)ch.frames.size() < kRevChunk) ch.frames.resize(kRevChunk);
    if (!d->frameAt(from)) return;
    revFills++;
    while (ch.count < kRevChunk) {
        if (!d->copyInto(ch.frames[ch.count])) break;
        ch.count++;
        double pos = d->position();
        if (pos + fd > x + eps) break;
        if (!d->frameAt(pos + fd + eps) || d->position() <= pos) break;   // end of the file
    }
}

FrameSlot* Engine::reverseFrame(const Media& m, double x, RevSource** out) {
    const double eps = 1e-4;
    auto covers = [&](RevSource& r, const RevChunk& ch) {
        if (!ch.count) return false;
        double fd = r.d->frameDuration();
        return x >= ch.frames[0].t - eps && x < ch.frames[ch.count - 1].t + fd - eps;
    };
    auto ready = [](RevSource& r) { return !r.job.valid() || r.job.wait_for(std::chrono::seconds(0)) == std::future_status::ready; };
    // one already holding x, else the least recently used one; a second one per media only when the
    // first is busy this frame (two reversed pieces of one recording on screen together)
    RevSource *rs = nullptr, *lru = nullptr;
    int mine = 0;
    for (auto& r : revs) {
        if (r->mediaId != m.id) continue;
        mine++;
        if (r->usedFrame == frameNo) continue;
        if (covers(*r, r->cur) || (ready(*r) && covers(*r, r->next))) { rs = r.get(); break; }
        if (!lru || r->lastUse < lru->lastUse) lru = r.get();
    }
    if (!rs) rs = lru;
    if (!rs) {
        if (mine >= 2) return nullptr;
        auto r = std::make_unique<RevSource>();
        r->mediaId = m.id;
        r->d = std::make_unique<VideoDecoder>();
        std::string err;
        if (!r->d->open(*gpu, store->manager(), m.path, err)) return nullptr;
        revs.push_back(std::move(r));
        rs = revs.back().get();
    }
    rs->usedFrame = frameNo;
    rs->lastUse = nowSec();
    if (!covers(*rs, rs->cur)) {
        if (rs->job.valid()) {
            if (!ready(*rs)) revWaits++;
            rs->job.wait();
            rs->job = {};
        }
        if (covers(*rs, rs->next)) std::swap(rs->cur, rs->next);
        else fillChunk(*rs, rs->cur, x);   // a jump: decode it now
        if (!rs->cur.count) return nullptr;
    }
    *out = rs;
    FrameSlot* f = &rs->cur.frames[0];
    for (int i = rs->cur.count - 1; i >= 0; i--)
        if (rs->cur.frames[i].t <= x + eps) { f = &rs->cur.frames[i]; break; }
    // start decoding the chunk that comes next (earlier in the media) while this one is shown
    double first = rs->cur.frames[0].t;
    if (!rs->job.valid() && first > eps) {
        double fd = rs->d->frameDuration();
        double nx = first - fd * 0.5;
        bool have = rs->next.count && nx >= rs->next.frames[0].t - eps && nx < rs->next.frames[rs->next.count - 1].t + fd - eps;
        if (!have) {
            RevSource* r = rs;
            rs->job = std::async(std::launch::async, [this, r, nx]() { fillChunk(*r, r->next, nx); });
        }
    }
    return f;
}

void Engine::harvest() {
    for (size_t i = 0; i < pending.size();) {
        auto& p = pending[i];
        if (p.fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            auto d = p.fut.get();
            if (d) {
                Pooled pd;
                pd.d = std::move(d);
                pd.mediaId = p.mediaId;
                pd.proxy = p.proxy;
                pool.push_back(std::move(pd));
            }
            pending.erase(pending.begin() + i);
        } else {
            i++;
        }
    }
}

// Picks the pooled decoder of this media that is cheapest to bring to time t:
// one just behind t (decode forward a few frames) beats one far away (seek).
// Interactive: a decoder already seeking in the background for this media is reused (retargeted).
Engine::Pooled* Engine::pick(const Media& m, double t, bool interactive) {
    Pooled* best = nullptr;
    double bestCost = 1e18;
    for (auto& p : pool) {
        if (p.mediaId != m.id || p.proxy != curProxy || p.usedFrame == frameNo) continue;
        if (p.busy()) {
            if (interactive) return &p;
            continue;
        }
        double pos = p.d->position();
        double cost = (pos >= 0 && t >= pos - 1e-4 && t - pos < 1.0) ? t - pos : 10 + std::fabs(t - pos);
        if (cost < bestCost) { bestCost = cost; best = &p; }
    }
    if (!best) {
        int key = m.id * 2 + (curProxy ? 1 : 0);
        if (failed.count(key)) return nullptr;
        auto d = std::make_unique<VideoDecoder>();
        std::string err;
        if (!d->open(*gpu, store->manager(), curProxy ? m.proxyPath : m.path, err)) {
            logf("decoder de %s%s falhou: %s", m.name.c_str(), curProxy ? " (proxy)" : "", err.c_str());
            failed[key] = true;
            return nullptr;
        }
        opensSync++;
        logf("decoder %s%s: %s", m.name.c_str(), curProxy ? " (proxy)" : "", d->hardware ? "GPU" : "software");
        Pooled pd;
        pd.d = std::move(d);
        pd.mediaId = m.id;
        pd.proxy = curProxy;
        pool.push_back(std::move(pd));
        best = &pool.back();
    }
    return best;
}

VideoDecoder* Engine::acquire(const Media& m, double t) {
    Pooled* p = pick(m, t, false);
    if (!p) return nullptr;
    p->usedFrame = frameNo;
    return p->d.get();
}

// Worker loop: decode toward job->target in short slices, picking up retargets between slices, until
// the decoder holds the exact frame for the latest target (or is told to stop).
static void seekWorker(VideoDecoder* d, std::shared_ptr<Engine::Job> job) {
    int stuck = 0;
    for (;;) {
        double tg;
        {
            std::lock_guard<std::mutex> l(job->m);
            if (job->stop || d->covers(job->target) || stuck >= 3) { job->running = false; return; }
            tg = job->target;
        }
        int before = d->framesDecoded;
        d->frameAt(tg, nowSec() + 0.015);
        stuck = d->framesDecoded == before ? stuck + 1 : 0;
    }
}

VideoDecoder* Engine::acquireInteractive(const Media& m, double t, bool& exact) {
    exact = false;
    Pooled* p = pick(m, t, true);
    if (!p) return nullptr;
    p->usedFrame = frameNo;
    VideoDecoder* d = p->d.get();
    auto job = p->job;
    {
        std::lock_guard<std::mutex> l(job->m);
        if (job->running) { job->target = t; return d; }   // worker will pick it up; show what it has
    }
    // Worker idle: the decoder is ours on this thread.
    if (d->covers(t)) { d->frameAt(t); exact = true; return d; }
    double pos = d->position();
    if (pos >= 0 && t > pos && t - pos <= 3.5 * d->frameDuration()) {   // 1-3 frames ahead: cheap, do it now
        d->frameAt(t);
        exact = d->covers(t);
        return d;
    }
    std::lock_guard<std::mutex> l(job->m);
    if (job->fut.valid()) job->fut.wait();   // previous worker already returned (running == false)
    job->target = t;
    job->running = true;
    job->fut = std::async(std::launch::async, seekWorker, d, job);
    seeksAsync++;
    return d;
}

void Engine::prefetch(const Project& p, double t, double ahead, bool proxy) {
    harvest();
    for (auto& c : p.clips) {
        const Clip* prev = nullptr;
        double s0 = c.start - p.xfadeOf(c, &prev) / 2;   // a crossfade shows the clip half a transition early
        if (s0 <= t || s0 > t + ahead || p.hidden[c.track] || !(c.streams & kVideo) || c.reverse) continue;
        Media* m = store->get(c.mediaId);
        bool px = proxy && m && m->proxyState == 2;
        if (!m || m->kind != MediaKind::Video || !m->hasVideo || failed.count(m->id * 2 + (px ? 1 : 0))) continue;
        double at = clampv(c.srcAt(s0), 0.0, std::max(0.0, m->duration - 0.5 / std::max(1.0, m->fps)));
        // Somebody already able to reach `at` cheaply? (e.g. the decoder of the piece right before). During a
        // crossfade between two pieces of the same recording both are on screen, so that one doesn't count.
        int need = (prev && prev->mediaId == c.mediaId && std::fabs(prev->srcAt(s0) - at) < 1.0) ? 2 : 1;
        int nearby = 0;
        for (auto& pd : pool) {
            if (pd.mediaId != m->id || pd.proxy != px) continue;
            double pos = pd.d->position();
            if (pos >= 0 && at >= pos - 1e-4 && at - pos < 1.0) nearby++;
        }
        for (auto& pe : pending) if (pe.mediaId == m->id && pe.proxy == px && std::fabs(pe.at - at) < 1.0) nearby++;
        if (nearby >= need || pending.size() >= 4) continue;
        Gpu* g = gpu;
        IMFDXGIDeviceManager* mgr = store->manager();
        std::wstring path = px ? m->proxyPath : m->path;
        Pending pe;
        pe.mediaId = m->id;
        pe.proxy = px;
        pe.at = at;
        pe.fut = std::async(std::launch::async, [g, mgr, path, at]() -> std::unique_ptr<VideoDecoder> {
            auto d = std::make_unique<VideoDecoder>();
            std::string err;
            if (!d->open(*g, mgr, path, err)) return nullptr;
            d->frameAt(at);
            return d;
        });
        pending.push_back(std::move(pe));
        opensAsync++;
    }
}

bool Engine::render(const Project& p, double t, bool interactive, bool proxy) {
    bool complete = true;
    harvest();
    if (!interactive) {
        bool any = false;
        for (auto& pd : pool) if (pd.busy()) any = true;
        if (any) quiesce();
    }
    frameNo++;
    comp.ensure(*gpu, p.width, p.height);
    gpu->clear(comp, 0, 0, 0);
    const float W = (float)p.width, H = (float)p.height;
    for (int track = 0; track < p.tracks; track++) {
        if (p.hidden[track]) continue;
        Piece ps[2];
        int np = piecesAt(p, track, t, ps);
      for (int k = 0; k < np; k++) {   // two pieces during a crossfade: the incoming one over the outgoing one
        const Clip* c = ps[k].c;
        if (!(c->streams & kVideo)) continue;
        Media* m = store->get(c->mediaId);
        if (!m || !m->hasVideo || m->width <= 0 || m->height <= 0) continue;
        LayerParams lp;
        float fit = std::min(W / m->width, H / m->height) * c->fx.scale;
        float w = m->width * fit, h = m->height * fit;
        float cx = W * 0.5f + c->fx.posX * W, cy = H * 0.5f + c->fx.posY * H;
        lp.x0 = cx - w / 2; lp.x1 = cx + w / 2; lp.y0 = cy - h / 2; lp.y1 = cy + h / 2;
        lp.opacity = c->fx.opacity * c->fade(t) * ps[k].alpha;
        lp.brightness = c->fx.brightness; lp.contrast = c->fx.contrast; lp.saturation = c->fx.saturation;
        if (!c->fx.effect.empty())
            if (const Effect* e = gpu->effect(c->fx.effect)) {
                lp.fx = e;
                lp.amount = c->fx.effectAmount;
                lp.time = (float)(t - c->start);
            }
        if (lp.opacity <= 0.001f) continue;
        if (m->kind == MediaKind::Image) {
            lp.mode = 1;
            gpu->drawLayer(comp, raw(m->image), nullptr, lp);
            continue;
        }
        // past the media's last frame (a crossfade reaching beyond the recording): hold the last frame
        // reversed: a quarter frame earlier, so `out` itself (the first frame after the range) is never shown
        double src = ps[k].src - (c->reverse && c->hold <= 0 ? 0.25 / std::max(1.0, m->fps) : 0);
        double st = clampv(src, 0.0, std::max(0.0, m->duration - 0.5 / std::max(1.0, m->fps)));
        if (c->reverse && c->hold <= 0 && !interactive) {   // playback / export backwards: chunk cache
            RevSource* rs = nullptr;
            FrameSlot* f = reverseFrame(*m, st, &rs);
            if (!f) continue;
            lp.mode = 0;
            lp.u1 = rs->d->cropU; lp.v1 = rs->d->cropV;
            lp.bt601 = rs->d->bt601; lp.fullRange = rs->d->fullRange;
            gpu->drawLayer(comp, f->viewY(), f->viewUV(), lp);
            continue;
        }
        curProxy = proxy && m->proxyState == 2;
        VideoDecoder* d;
        if (interactive) {
            bool exact = false;
            d = acquireInteractive(*m, st, exact);
            if (!exact) complete = false;
            if (!d || d->position() < 0) continue;   // nothing decoded yet: layer stays empty this frame
        } else {
            d = acquire(*m, st);
            if (!d || !d->frameAt(st)) continue;
        }
        lp.mode = 0;
        lp.u1 = d->cropU; lp.v1 = d->cropV;
        lp.bt601 = d->bt601; lp.fullRange = d->fullRange;
        gpu->drawLayer(comp, d->srvY(), d->srvUV(), lp);
      }
    }
    gpu->unbind();
    return complete;
}

// WSOLA time stretch: overlap-adds Hann windows of the input at a hop of H*speed, each one nudged (within
// +-delta) to where it best lines up with the natural continuation of the previous window, so the waveform
// stays continuous and the pitch stays the same. Reads int16 stereo frames [0, n), writes ~n/speed frames
// to `w` as they become final (only one window is ever held in RAM).
static void wsola(const int16_t* in, size_t n, double speed, AudioCacheWriter& w) {
    const int N = 1536, H = N / 2, delta = 384, L = 384;   // window, output hop, search radius, match length
    const float k16 = 1.f / 32768.f;
    size_t outN = (size_t)(n / speed);
    std::vector<float> acc((size_t)N * 2, 0.f);   // output frames [k*H, k*H + N)
    std::vector<float> win(N);
    for (int i = 0; i < N; i++) win[i] = 0.5f - 0.5f * cosf(2 * 3.14159265f * i / N);
    auto mono = [&](long long i) -> float { return (i < 0 || i >= (long long)n) ? 0.f : (float)in[i * 2] + in[i * 2 + 1]; };
    long long prev = 0;
    size_t written = 0;
    for (size_t k = 0; written < outN; k++) {
        long long nominal = std::llround((double)k * H * speed), best = nominal;
        if (k > 0) {
            long long nat = prev + H;
            auto corr = [&](long long x, int stp) {
                double sum = 0;
                for (int j = 0; j < L; j += stp) sum += mono(x + j) * mono(nat + j);
                return sum;
            };
            double bc = -1e300;
            for (long long x = nominal - delta; x <= nominal + delta; x += 4) {
                double cc = corr(x, 2);
                if (cc > bc) { bc = cc; best = x; }
            }
            long long c0 = best;
            bc = -1e300;
            for (long long x = c0 - 3; x <= c0 + 3; x++) {
                double cc = corr(x, 1);
                if (cc > bc) { bc = cc; best = x; }
            }
            best = std::max(0LL, best);
        }
        for (int i = 0; i < N; i++) {
            long long si = best + i;
            if (si >= (long long)n) break;
            float wv = (k == 0 && i < H) ? 1.f : win[i];   // no fade-in on the very first window
            acc[i * 2] += in[si * 2] * k16 * wv;
            acc[i * 2 + 1] += in[si * 2 + 1] * k16 * wv;
        }
        // the first H frames get no more overlap: write them, slide the window
        for (int i = 0; i < H && written < outN; i++, written++) w.put(acc[i * 2], acc[i * 2 + 1]);
        std::copy(acc.begin() + H * 2, acc.end(), acc.begin());
        std::fill(acc.end() - H * 2, acc.end(), 0.f);
        prev = best;
    }
}

const Engine::Stretch* Engine::stretchFor(const Media& m, const Clip& c, bool wait) {
    if (m.audioState.load(std::memory_order_acquire) != 1) return nullptr;
    int sm = (int)std::lround(c.speed * 1000);
    double mediaDur = m.audioFrames() / (double)kRate;
    // whole seconds around the used range (+2 s for crossfades), so small trims reuse it
    double a = std::max(0.0, std::floor(c.in - 2)), b = std::min(mediaDur, std::ceil(c.out + 2));
    std::shared_ptr<Stretch> hit;
    for (auto& st : stretches)
        if (st->mediaId == m.id && st->speedMilli == sm && st->a == a && st->b == b) hit = st;
    if (!hit) {
        hit = std::make_shared<Stretch>();
        hit->mediaId = m.id; hit->speedMilli = sm; hit->a = a; hit->b = b;
        size_t f0 = std::min(m.audioFrames(), (size_t)(a * kRate)), f1 = std::min(m.audioFrames(), (size_t)(b * kRate));
        // reads the media's mapped cache directly (it outlives us: removed media are parked, not freed)
        const int16_t* src = m.pcm->data + f0 * 2;
        size_t n = f1 - f0;
        double speed = sm / 1000.0;
        Stretch* raw = hit.get();
        int mid = m.id;
        hit->fut = std::async(std::launch::async, [raw, speed, src, n, mid]() {
            AudioCacheWriter w((L"x" + std::to_wstring(mid)).c_str());
            wsola(src, n, speed, w);
            raw->pcm = w.finish();
            raw->ready.store(true, std::memory_order_release);
        });
        stretches.push_back(hit);
        stretchesMade++;
    }
    if (!hit->ready.load(std::memory_order_acquire)) {
        if (!wait) return nullptr;
        hit->fut.wait();
    }
    return hit.get();
}

void Engine::warmAudio(const Project& p) {
    for (auto& c : p.clips) {
        if (c.speed == 1 || !c.keepPitch || !(c.streams & kAudio)) continue;
        if (Media* m = store->get(c.mediaId)) stretchFor(*m, c, false);
    }
}

void Engine::mix(const Project& p, double t0, int n, float* out, bool wait) {
    std::fill(out, out + (size_t)n * 2, 0.f);
    const double t1 = t0 + (double)n / kRate;
    for (auto& c : p.clips) {
        if (c.track < 0 || c.track >= kMaxTracks || p.muted[c.track] || !(c.streams & kAudio) || c.hold > 0) continue;
        if (c.fx.volume <= 0) continue;
        // crossfades: the outgoing clip keeps playing half a transition past its end, the incoming one
        // starts half a transition early, with linear ramps that sum to 1
        double din = p.xfadeOf(c) / 2;
        const Clip* nx = p.nextAdjacent(c);
        double dout = nx ? p.xfadeOf(*nx) / 2 : 0;
        double cs = c.start - din, ce = c.end() + dout;
        if (ce <= t0 || cs >= t1) continue;
        Media* m = store->get(c.mediaId);
        if (!m || m->audioState.load(std::memory_order_acquire) != 1) continue;
        if (!m->audioFrames()) continue;
        const int16_t* pcm = m->pcm->data;
        const long long total = (long long)m->audioFrames();
        const Stretch* st = (c.speed != 1 && c.keepPitch) ? stretchFor(*m, c, wait) : nullptr;
        if (st && !st->pcm) st = nullptr;   // stretch failed (disk?): fall back to resampling
        const long long stTotal = st ? (long long)st->pcm->frames : 0;
        const float k16 = 1.f / 32768.f;
        int i0 = std::max(0, (int)std::ceil((cs - t0) * kRate));
        int i1 = std::min(n, (int)std::ceil((ce - t0) * kRate));
        // speed 1: source frame = (c.in + (t - c.start)) * rate, advances 1 per output frame
        long long base = std::llround((c.in - c.start + t0) * kRate);
        bool fades = c.fx.fadeIn > 0 || c.fx.fadeOut > 0;
        for (int i = i0; i < i1; i++) {
            double t = t0 + (double)i / kRate;
            float g = c.fx.volume;
            if (fades) g *= c.fade(t);
            if (din > 0 && t < c.start + din) g *= (float)clampv((t - cs) / (2 * din), 0.0, 1.0);
            if (dout > 0 && t > c.end() - dout) g *= (float)clampv((ce - t) / (2 * dout), 0.0, 1.0);
            float l, r;
            if (c.speed == 1 && !c.reverse) {
                long long si = base + i;
                if (si < 0 || si >= total) continue;
                l = pcm[si * 2] * k16; r = pcm[si * 2 + 1] * k16;
            } else {
                // stretched copy (same pitch) or plain resampling (pitch follows the speed)
                const int16_t* buf = st ? st->pcm->data : pcm;
                long long cnt = st ? stTotal : total;
                double pos = st ? (c.srcAt(t) - st->a) / c.speed * kRate : c.srcAt(t) * kRate;
                long long si = (long long)std::floor(pos);
                if (si < 0 || si + 1 >= cnt) continue;
                float fr = (float)(pos - si);
                l = (buf[si * 2] + (buf[si * 2 + 2] - buf[si * 2]) * fr) * k16;
                r = (buf[si * 2 + 1] + (buf[si * 2 + 3] - buf[si * 2 + 1]) * fr) * k16;
            }
            out[i * 2] += l * g;
            out[i * 2 + 1] += r * g;
        }
    }
    for (int i = 0; i < n * 2; i++) {
        float x = out[i];
        // soft knee above 0.9 so stacked tracks don't hard clip
        if (x > 0.9f) x = 0.9f + 0.1f * std::tanh((x - 0.9f) * 10.f);
        else if (x < -0.9f) x = -0.9f - 0.1f * std::tanh((-x - 0.9f) * 10.f);
        out[i] = x;
    }
}

void Engine::collect(const Project& p) {
    harvest();
    // reverse caches: only while a reversed clip of that media exists and was shown recently
    for (size_t i = 0; i < revs.size();) {
        bool used = false;
        for (auto& c : p.clips) if (c.mediaId == revs[i]->mediaId && c.reverse) used = true;
        if (!used || nowSec() - revs[i]->lastUse > 15) revs.erase(revs.begin() + i);
        else i++;
    }
    // stretched audio no clip uses any more (speed or range changed)
    for (size_t i = 0; i < stretches.size();) {
        auto& st = *stretches[i];
        bool used = false;
        for (auto& c : p.clips)
            if (c.mediaId == st.mediaId && std::lround(c.speed * 1000) == st.speedMilli && c.keepPitch &&
                c.in >= st.a && c.out <= st.b + 1e-6) used = true;
        if (!used && st.ready.load()) stretches.erase(stretches.begin() + i);
        else i++;
    }
    double now = nowSec();
    std::unordered_map<int, int> perMedia;
    // newest first so the per-media cap drops the stalest ones
    std::sort(pool.begin(), pool.end(), [](const Pooled& a, const Pooled& b) { return a.d->lastUse > b.d->lastUse; });
    for (size_t i = 0; i < pool.size();) {
        bool used = false;
        for (auto& c : p.clips) if (c.mediaId == pool[i].mediaId) { used = true; break; }
        int& n = perMedia[pool[i].mediaId];
        if (pool[i].busy()) { n++; i++; continue; }
        if (!used || now - pool[i].d->lastUse > 180.0 || n >= 4) pool.erase(pool.begin() + i);
        else { n++; i++; }
    }
}
