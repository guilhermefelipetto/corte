// corte.exe --selftest <pasta-de-midia> <pasta-de-saida>
// Runs the whole pipeline without a window: import, edit, composite, UI, audio mix, export, reopen.
#include "editor.h"

static int gPass = 0, gFail = 0;
// CI machines have no GPU (software OpenGL, software decode): there, time limits and the hardware checks are
// reported but don't fail the run. PERF(x) wraps such a condition.
static const bool gNoPerf = getenv("CORTE_NO_PERF") != nullptr;
#define PERF(x) (gNoPerf || (x))
static void check(bool ok, const char* what, const std::string& detail = "") {
    (ok ? gPass : gFail)++;
    logf("[%s] %s%s%s", ok ? "OK  " : "FALHA", what, detail.empty() ? "" : " -> ", detail.c_str());
}

static double avgLuma(Gpu& g, RenderTarget& rt) {
    std::vector<uint8_t> px;
    if (!g.readPixels(rt, px)) return -1;
    double sum = 0;
    size_t n = 0;
    for (int y = 0; y < rt.h; y += 4)
        for (int x = 0; x < rt.w; x += 4) {
            const uint8_t* p = px.data() + ((size_t)y * rt.w + x) * 4;
            sum += 0.0722 * p[0] + 0.7152 * p[1] + 0.2126 * p[2];
            n++;
        }
    return n ? sum / n : -1;
}

static const std::wstring S(1, plat::kSep);   // path separator

static Media* findMedia(MediaStore& s, const char* prefix) {
    for (auto& m : s.items) if (m->name.rfind(prefix, 0) == 0) return m.get();
    return nullptr;
}

static double rms(const std::vector<float>& v) {
    double s = 0;
    for (float x : v) s += (double)x * x;
    return v.empty() ? 0 : std::sqrt(s / v.size());
}

int selftest(const std::wstring& mediaDir, const std::wstring& outDir) {
    plat::makeDir(outDir);
    logInit(outDir + S + L"selftest.log");
    double tStart = nowSec();
    logf("Corte selftest");
    Gpu gpu;
    std::string err;
    if (!gpu.init(nullptr, 1.0f, err)) { logf("GPU falhou: %s", err.c_str()); return 2; }
    logf("GPU: %s (video support: %s)", gpu.adapterName.c_str(), gpu.hwVideo ? "sim" : "nao");
    auto ed = std::make_unique<Editor>();
    if (!ed->init(gpu, nullptr, err)) { logf("editor falhou: %s", err.c_str()); return 2; }

    // ---- import
    std::vector<std::wstring> files;
    for (auto& f : plat::list(mediaDir, L"")) files.push_back(mediaDir + S + f.name);
    std::sort(files.begin(), files.end());
    double t0 = nowSec();
    ed->importFiles(files);
    logf("import de %zu arquivos: %.0f ms", files.size(), (nowSec() - t0) * 1000);
    for (int i = 0; i < 300 && ed->store.busy(); i++) Sleep(50);
    check(!ed->store.busy(), "audio decodificado em segundo plano", std::to_string((nowSec() - t0) * 1000) + " ms");

    Media* A = findMedia(ed->store, "a_");
    Media* B = findMedia(ed->store, "b_");
    Media* C = findMedia(ed->store, "c_");
    Media* D = findMedia(ed->store, "d_");
    check(A && A->hasVideo && A->hasAudio && A->width == 1920 && A->height == 1080, "A: 1080p com audio",
          A ? std::to_string(A->width) + "x" + std::to_string(A->height) + " fps=" + std::to_string(A->fps) : "nao importou");
    check(A && std::fabs(A->fps - 60) < 0.1 && std::fabs(A->duration - 6) < 0.1, "A: 60 fps, 6 s");
    check(B && B->width == 1280 && B->height == 720 && std::fabs(B->fps - 30) < 0.1, "B: 720p30");
    check(C && !C->hasVideo && C->hasAudio && C->kind == MediaKind::Audio, "C: so audio (wav)");
    check(D && D->kind == MediaKind::Image && D->width == 800, "D: imagem png");
    check(A && A->thumb, "miniatura gerada");
    check(ed->proj.width == 1920 && ed->proj.height == 1080 && std::fabs(ed->proj.fps - 60) < 0.01,
          "projeto adotou o formato do 1o video");
    if (!A || !B || !C || !D) { logf("midia de teste faltando, abortando"); ed->shutdown(); return 1; }
    check(A->audioState == 1 && std::fabs(A->audioFrames() / (double)kRate - 6) < 0.1, "A: audio 6 s em 48 kHz");
    check(B->audioState == 1 && std::fabs(B->audioFrames() / (double)kRate - 5) < 0.1, "B: 44.1k reamostrado pra 48k",
          std::to_string(B->audioFrames() / (double)kRate) + " s");

    // ---- decoder
    {
        VideoDecoder dec;
        std::string e2;
        bool ok = dec.open(gpu, ed->store.manager(), A->path, e2);
        check(ok, "decoder abriu A", ok ? (dec.hardware ? "GPU/DXVA" : "software") : e2);
        if (ok) {
            check(PERF(dec.hardware), "decode por hardware");
            double s = nowSec();
            int n = 0;
            for (int i = 0; i < 300; i++) if (dec.frameAt(i / 60.0)) n++;
            double el = nowSec() - s;
            char b[96];
            snprintf(b, sizeof(b), "%d frames em %.0f ms = %.0f fps", n, el * 1000, n / el);
            check(n == 300 && PERF(n / el > 120), "decode sequencial 1080p60", b);
            s = nowSec();
            const double pos[] = {5.0, 0.5, 3.2, 1.1, 4.7, 0.0, 2.9, 5.8, 1.7, 3.3};
            for (double p : pos) dec.frameAt(p);
            el = (nowSec() - s) / 10;
            snprintf(b, sizeof(b), "%.1f ms por seek aleatorio", el * 1000);
            check(PERF(el < 0.25), "seek/scrub", b);
        }
    }

    // ---- frame accuracy: e_frames.mp4 has luma 16+3N on frame N (B-frames, GOP 30)
    if (Media* E = findMedia(ed->store, "e_")) {
        VideoDecoder dec;
        std::string e2;
        if (dec.open(gpu, ed->store.manager(), E->path, e2)) {
            RenderTarget rt;
            rt.ensure(gpu, 64, 48);
            const int order[] = {0, 1, 2, 10, 30, 59, 31, 29, 5, 45, 44, 0};
            int bad = 0;
            std::string detail;
            for (int k : order) {
                dec.frameAt(k / 60.0 + 0.001);
                gpu.clear(rt, 0, 0, 0);
                LayerParams lp;
                lp.x0 = 0; lp.y0 = 0; lp.x1 = 64; lp.y1 = 48;
                lp.u1 = dec.cropU; lp.v1 = dec.cropV;
                lp.bt601 = dec.bt601; lp.fullRange = dec.fullRange;
                gpu.drawLayer(rt, dec.srvY(), dec.srvUV(), lp);
                double l = avgLuma(gpu, rt);
                int got = (int)std::lround(l * 219.0 / 255.0 / 3.0);
                if (got != k) { bad++; detail += std::to_string(k) + "->" + std::to_string(got) + " "; }
            }
            check(bad == 0, "decode/seek no frame exato (B-frames)", bad ? detail : "12 posicoes conferidas");
        } else {
            check(false, "abrir e_frames.mp4", e2);
        }
    }

    // ---- interactive scrub: seeks run on a worker, the UI call returns at once, and it settles on the exact frame
    if (Media* E = findMedia(ed->store, "e_")) {
        Engine eng2;
        eng2.init(gpu, ed->store);
        Project Q;
        Q.width = 320; Q.height = 240; Q.fps = 60;
        edit::addClip(Q, *E, 0, 0);
        eng2.render(Q, 0);   // opens the decoder (sync, once)
        auto frameOnScreen = [&]() { return (int)std::lround(avgLuma(gpu, eng2.comp) * 219.0 / 255.0 / 3.0); };
        double worst = 0;
        auto call = [&](double t) {
            double s = nowSec();
            bool ex = eng2.render(Q, t, true);
            worst = std::max(worst, nowSec() - s);
            return ex;
        };
        auto settle = [&](double t) {
            for (int i = 0; i < 3000; i++) { if (call(t)) return true; Sleep(1); }
            return false;
        };
        int bad = 0;
        std::string detail;
        for (int k : {50, 3, 40, 12, 59, 0}) {
            bool ok = settle(k / 60.0);
            int got = frameOnScreen();
            if (!ok || got != k) { bad++; detail += std::to_string(k) + "->" + std::to_string(got) + " "; }
        }
        // a drag: target changes every 4 ms, backward then forward, then the mouse stops at frame 37
        for (int k = 58; k >= 5; k -= 2) { call(k / 60.0); Sleep(4); }
        for (int k = 5; k <= 37; k += 3) { call(k / 60.0); Sleep(4); }
        bool ok = settle(37 / 60.0);
        int got = frameOnScreen();
        if (!ok || got != 37) { bad++; detail += "arrasto 37->" + std::to_string(got) + " "; }
        char b[160];
        snprintf(b, sizeof(b), "pior chamada da UI %.1f ms, %d seeks em segundo plano %s", worst * 1000, eng2.seeksAsync,
                 detail.c_str());
        check(bad == 0 && PERF(worst < 0.015) && eng2.seeksAsync > 0, "scrub nao trava a UI e assenta no frame exato", b);
    }

    // ---- M2: speed, crossfade, unlink, filmstrip (own engine + projects, the main timeline stays as is)
    {
        Media* E = findMedia(ed->store, "e_");
        Media* C = findMedia(ed->store, "c_");
        Media* A = findMedia(ed->store, "a_");
        Engine eng2;
        eng2.init(gpu, ed->store);
        auto frameOnScreen = [&]() { return avgLuma(gpu, eng2.comp) * 219.0 / 255.0 / 3.0; };
        // speed: e_frames shows frame N at N/60 s
        if (E) {
            Project Q;
            Q.width = 320; Q.height = 240; Q.fps = 60;
            int id = edit::addClip(Q, *E, 0, 0);
            edit::setSpeed(Q, id, 0.5);
            double len05 = Q.find(id)->length();
            eng2.render(Q, 0.5);
            double f05 = frameOnScreen();
            edit::setSpeed(Q, id, 2);
            double len2 = Q.find(id)->length();
            eng2.render(Q, 0.25);
            double f2 = frameOnScreen();
            char b[160];
            snprintf(b, sizeof(b), "0,5x: %.2f s, em 0,5 s frame %.1f (esperado 15) | 2x: %.2f s, em 0,25 s frame %.1f (esperado 30)",
                     len05, f05, len2, f2);
            check(std::fabs(len05 - 2) < 1e-6 && std::fabs(len2 - 0.5) < 1e-6 && std::fabs(f05 - 15) < 0.6 && std::fabs(f2 - 30) < 0.6,
                  "velocidade do clipe (duracao e frame certo)", b);
        }
        // crossfade: e_frames twice in a row, 0.5 s transition centered on the cut at 1.0 s
        if (E) {
            Project Q;
            Q.width = 320; Q.height = 240; Q.fps = 60;
            edit::addClip(Q, *E, 0, 0);
            int b2 = edit::addClip(Q, *E, 0, 1.0);
            Q.find(b2)->xfade = 0.5f;
            eng2.render(Q, 0.70);
            double fa = frameOnScreen();   // before the transition: frame 42
            eng2.render(Q, 0.80);
            double fb = frameOnScreen();   // 10% in: 0.9*48 + 0.1*0
            eng2.render(Q, 1.00);
            double fc = frameOnScreen();   // half: 0.5*59 (A holds its last frame) + 0.5*0
            eng2.render(Q, 1.30);
            double fd = frameOnScreen();   // after: B's frame 18
            char b[160];
            snprintf(b, sizeof(b), "0,70 s %.1f (42) | 0,80 s %.1f (43,2) | 1,00 s %.1f (29,5) | 1,30 s %.1f (18)", fa, fb, fc, fd);
            check(std::fabs(fa - 42) < 0.8 && std::fabs(fb - 43.2) < 1.2 && std::fabs(fc - 29.5) < 1.2 && std::fabs(fd - 18) < 0.8,
                  "crossfade de video mistura os dois clipes", b);
        }
        // audio: tone 220 Hz. Same pitch when stretched, an octave down when just slowed
        if (C) {
            for (int i = 0; i < 200 && C->audioState.load() == 0; i++) Sleep(10);
            auto freq = [&](const Project& Q, double t) {
                std::vector<float> buf(9600 * 2);
                eng2.mix(Q, t, 9600, buf.data(), true);
                int zc = 0;
                for (int i = 1; i < 9600; i++) if ((buf[(i - 1) * 2] < 0) != (buf[i * 2] < 0)) zc++;
                return zc / 2.0 / 0.2;
            };
            Project Q;
            Q.fps = 60;
            int id = edit::addClip(Q, *C, 0, 0);
            double f1 = freq(Q, 1.0);
            edit::setSpeed(Q, id, 0.5);
            double t0 = nowSec();
            double fKeep = freq(Q, 3.0);
            double stretchMs = (nowSec() - t0) * 1000;
            Q.find(id)->keepPitch = false;
            double fLow = freq(Q, 3.0);
            edit::setSpeed(Q, id, 2);
            Q.find(id)->keepPitch = true;
            double fFast = freq(Q, 0.5);
            char b[192];
            snprintf(b, sizeof(b), "1x %.0f Hz | 0,5x mantendo tom %.0f Hz (esticado em %.0f ms) | 0,5x sem manter %.0f Hz | 2x %.0f Hz",
                     f1, fKeep, stretchMs, fLow, fFast);
            check(std::fabs(f1 - 220) < 8 && std::fabs(fKeep - 220) < 12 && std::fabs(fLow - 110) < 8 && std::fabs(fFast - 220) < 12,
                  "audio com velocidade: mantem o tom (ou nao, se desligado)", b);
            // audio crossfade across a split of one continuous tone: indistinguishable from no transition
            Project R;
            R.fps = 60;
            int r1 = edit::addClip(R, *C, 0, 0);
            int r2 = edit::split(R, r1, 2.0);
            std::vector<float> plain(48000 * 2), faded(48000 * 2);
            eng2.mix(R, 1.5, 48000, plain.data());
            R.find(r2)->xfade = 1.0f;
            eng2.mix(R, 1.5, 48000, faded.data());
            float md = 0;
            for (size_t i = 0; i < plain.size(); i++) md = std::max(md, std::fabs(plain[i] - faded[i]));
            check(r2 && md < 1e-3, "crossfade de audio num corte do mesmo som nao muda nada", "diferenca maxima " + std::to_string(md));
            // two different sounds: inside the transition the outgoing one fades while the incoming one rises
            if (Media* A2 = findMedia(ed->store, "a_")) {
                for (int i = 0; i < 300 && A2->audioState.load() == 0; i++) Sleep(10);
                Project X;
                X.fps = 60;
                edit::addClip(X, *C, 0, 0);            // 220 Hz, 0..4 s
                int x2 = edit::addClip(X, *A2, 0, 4.0);  // 440 Hz from 4 s
                std::vector<float> w(960 * 2);
                auto rmsAt = [&](double t) { eng2.mix(X, t, 960, w.data()); return rms(w); };
                double cOnly = rmsAt(3.0), noX = rmsAt(3.80);
                X.find(x2)->xfade = 1.0f;
                double early = rmsAt(3.0), inside = rmsAt(3.80), later = rmsAt(4.40);
                eng2.mix(X, 3.80, 960, w.data());
                int zc = 0;
                for (int i = 1; i < 960; i++) if ((w[(i - 1) * 2] < 0) != (w[i * 2] < 0)) zc++;
                char xb[160];
                snprintf(xb, sizeof(xb), "rms antes %.3f/%.3f, no meio %.3f (sem transicao %.3f), depois %.3f, %.0f cruzamentos/s", cOnly, early,
                         inside, noX, later, zc / 0.02);
                check(std::fabs(cOnly - early) < 1e-4 && std::fabs(inside - noX) > 0.005 && later > 0.01,
                      "crossfade de audio entre sons diferentes", xb);
            }
        }
        // unlink: same picture and the same sound, now as two clips
        if (A) {
            for (int i = 0; i < 300 && A->audioState.load() == 0; i++) Sleep(10);
            Project Q;
            Q.width = 640; Q.height = 360; Q.fps = 60;
            int v = edit::addClip(Q, *A, 1, 0);
            std::vector<float> before(4800 * 2), after(4800 * 2);
            eng2.mix(Q, 2.0, 4800, before.data());
            eng2.render(Q, 2.0);
            double l0 = avgLuma(gpu, eng2.comp);
            int a = edit::unlinkAudio(Q, v);
            eng2.mix(Q, 2.0, 4800, after.data());
            eng2.render(Q, 2.0);
            double l1 = avgLuma(gpu, eng2.comp);
            float md = 0;
            for (size_t i = 0; i < before.size(); i++) md = std::max(md, std::fabs(before[i] - after[i]));
            const Clip* ca = Q.find(a);
            const Clip* cv = Q.find(v);
            char b[160];
            snprintf(b, sizeof(b), "audio na T%d, video so imagem %d, diferenca do som %.6f, luma %.1f -> %.1f", ca ? ca->track + 1 : 0,
                     cv && cv->streams == kVideo, md, l0, l1);
            check(ca && ca->track == 0 && ca->streams == kAudio && cv->streams == kVideo && md < 1e-6 && std::fabs(l0 - l1) < 0.01,
                  "separar audio do video", b);
            // the new fields survive save/load
            Q.find(v)->speed = 0.5; Q.find(v)->keepPitch = false; Q.find(v)->xfade = 0.75f;
            std::wstring pp = outDir + S + L"m2.corte";
            std::string e2;
            Project L;
            bool ok = saveProject(Q, ed->store, pp, e2) && loadProject(L, ed->store, pp, e2);
            const Clip* lv = L.find(v);
            const Clip* la = L.find(a);
            check(ok && lv && la && lv->speed == 0.5 && !lv->keepPitch && lv->xfade == 0.75f && lv->streams == kVideo &&
                      la->streams == kAudio,
                  "projeto salva velocidade, transicao e audio separado");
        }
        // filmstrip: frames along the clip, made in the background without blocking
        if (A) {
            FilmstripMaker fm;
            fm.init(gpu, ed->store);
            double t0 = nowSec(), worst = 0;
            std::vector<int> ids{A->id};
            while (nowSec() - t0 < 20) {
                double s0 = nowSec();
                fm.update(ids, 0.003);
                worst = std::max(worst, nowSec() - s0);
                if (!fm.working() && A->stripDone) break;
                Sleep(4);
            }
            fm.shutdown();
            char b[128];
            snprintf(b, sizeof(b), "%zu quadros (1 a cada %.2f s) em %.2f s, pior chamada da UI %.1f ms", A->strip.size(),
                     A->stripStep, nowSec() - t0, worst * 1000);
            check(A->stripDone && A->strip.size() == 12 && PERF(worst < 0.02), "miniaturas ao longo do clipe (filmstrip)", b);
        }
        // freeze frame: e_frames 0..1 s then a second clip at 1 s; freeze at 0.5 s for 2 s
        if (E) {
            Project Q;
            Q.width = 320; Q.height = 240; Q.fps = 60;
            int e1 = edit::addClip(Q, *E, 0, 0);
            int e2 = edit::addClip(Q, *E, 0, 1.0);
            int still = edit::freezeFrame(Q, e1, 0.5, 2.0);
            eng2.render(Q, 1.5);
            double fStill = frameOnScreen();
            eng2.render(Q, 2.6);
            double fAfter = frameOnScreen();
            std::vector<float> buf(4800 * 2);
            const Clip* s2 = Q.find(e2);
            char b[160];
            snprintf(b, sizeof(b), "%zu clipes, congelado mostra %.1f (30), depois %.1f (36), proximo clipe foi pra %.2f s (3,00)",
                     Q.clips.size(), fStill, fAfter, s2 ? s2->start : -1);
            check(still && Q.clips.size() == 4 && std::fabs(fStill - 30) < 0.6 && std::fabs(fAfter - 36) < 0.6 && s2 &&
                      std::fabs(s2->start - 3.0) < 1e-6,
                  "congelar frame no playhead", b);
        }
        // reverse: e_frames backwards, played like the preview / export do (one render per frame, in order)
        if (E) {
            Project Q;
            Q.width = 320; Q.height = 240; Q.fps = 60;
            int id = edit::addClip(Q, *E, 0, 0);
            Q.find(id)->reverse = true;
            int bad = 0, fills0 = eng2.revFills;
            std::string detail;
            for (int k = 0; k < 60; k++) {
                eng2.render(Q, k / 60.0);
                int got = (int)std::lround(frameOnScreen());
                if (got != 59 - k) { bad++; if (bad < 6) detail += std::to_string(k) + "->" + std::to_string(got) + " "; }
            }
            // scrubbing a reversed clip (paused preview) goes through the normal background seek
            bool settled = false;
            for (int i = 0; i < 3000 && !settled; i++) { settled = eng2.render(Q, 0.5, true); if (!settled) Sleep(1); }
            double fScrub = frameOnScreen();
            char b[192];
            snprintf(b, sizeof(b), "60 frames de tras pra frente, %d errados %s; %d blocos decodificados; scrub em 0,5 s -> %.1f (29)", bad,
                     detail.c_str(), eng2.revFills - fills0, fScrub);
            check(bad == 0 && eng2.revFills - fills0 <= 4 && std::fabs(fScrub - 29) < 0.6, "clipe invertido toca de tras pra frente no frame certo", b);
        }
        // reverse cost on 1080p60 (GOP 1 s): time per frame while playing it backwards, and the VRAM it holds
        if (A) {
            Project Q;
            Q.width = 1920; Q.height = 1080; Q.fps = 60;
            int id = edit::addClip(Q, *A, 0, 0);
            Q.find(id)->reverse = true;
            eng2.render(Q, 0);   // opens the decoder
            double worst = 0, sum = 0;
            int n = 0;
            for (double t = 1.0 / 60; t < 5.9; t += 1.0 / 60) {
                double s0 = nowSec();
                eng2.render(Q, t);
                double dt = nowSec() - s0;
                worst = std::max(worst, dt); sum += dt; n++;
                while (nowSec() - s0 < 1.0 / 60) Sleep(1);   // real time, like playback
            }
            char b[160];
            snprintf(b, sizeof(b), "1080p ao contrario: media %.2f ms por frame (%.0f fps possiveis), pior %.1f ms, esperas %d, VRAM do cache %.0f MB",
                     sum / n * 1000, n / sum, worst * 1000, eng2.revWaits, eng2.reverseBytes() / 1048576.0);
            check(PERF(sum / n < 1.0 / 60 && worst < 1.0 / 60), "inverter 1080p60 roda em tempo real (sem engasgo)", b);
        }
        // reversed audio: the tone is still a tone (220 Hz), just backwards
        if (C) {
            Project Q;
            Q.fps = 60;
            int id = edit::addClip(Q, *C, 0, 0);
            Q.find(id)->reverse = true;
            std::vector<float> buf(9600 * 2);
            eng2.mix(Q, 1.0, 9600, buf.data(), true);
            int zc = 0;
            for (int i = 1; i < 9600; i++) if ((buf[(i - 1) * 2] < 0) != (buf[i * 2] < 0)) zc++;
            check(std::fabs(zc / 2.0 / 0.2 - 220) < 10 && rms(buf) > 0.05, "audio invertido", std::to_string(zc / 0.4) + " Hz");
        }
        eng2.reset();
    }

    // ---- proxy: made in the background, same picture, much faster to land on a clicked frame
    if (Media* A = findMedia(ed->store, "a_")) {
        std::wstring pdir = outDir + S + L"proxies";
        {   // start clean
            for (auto& f : plat::list(pdir, L"")) plat::removeFile(pdir + S + f.name);
        }
        ProxyMaker pm;
        pm.init(gpu, ed->store, pdir);
        bool wanted1 = ProxyMaker::wants(*A, 1), wanted2 = ProxyMaker::wants(*A, 2);
        double t0 = nowSec(), worst = 0;
        while (nowSec() - t0 < 30) {
            double s0 = nowSec();
            pm.update(2, 0.004);
            worst = std::max(worst, nowSec() - s0);
            if (A->proxyState == 2 || A->proxyState == -1) break;
            Sleep(2);
        }
        double made = nowSec() - t0;
        pm.shutdown();
        int pw = 0, ph = 0;
        {
            VideoDecoder dec;
            std::string e2;
            if (A->proxyState == 2 && dec.open(gpu, ed->store.manager(), A->proxyPath, e2) && dec.frameAt(5.9)) { pw = dec.dispW; ph = dec.dispH; }
        }
        double kb = plat::fileSize(A->proxyPath) / 1024.0;
        Engine eng3;
        eng3.init(gpu, ed->store);
        Project Q;
        Q.width = 1920; Q.height = 1080; Q.fps = 60;
        edit::addClip(Q, *A, 0, 0);
        eng3.render(Q, 2.5, false, false);
        double lFull = avgLuma(gpu, eng3.comp);
        eng3.render(Q, 2.5, false, true);
        double lProxy = avgLuma(gpu, eng3.comp);
        // clicks at random spots: time until the exact frame is on screen, original vs proxy
        auto clicks = [&](bool proxy) {
            eng3.reset();
            eng3.render(Q, 0, false, proxy);
            const double ts[] = {4.7, 0.6, 3.3, 5.5, 1.9, 2.8, 0.2, 4.1};
            double sum = 0;
            for (double t : ts) {
                double s0 = nowSec();
                for (int i = 0; i < 3000 && !eng3.render(Q, t, true, proxy); i++) Sleep(1);
                sum += nowSec() - s0;
            }
            return sum / 8;
        };
        double cFull = clicks(false), cProxy = clicks(true);
        eng3.reset();
        char b[256];
        snprintf(b, sizeof(b), "feito em %.2f s (pior chamada da UI %.1f ms), %dx%d, %.0f KB; luma %.1f vs original %.1f; clique->frame exato: original %.1f ms, proxy %.1f ms; quer: acima de 1440p %d, todos %d",
                 made, worst * 1000, pw, ph, kb, lProxy, lFull, cFull * 1000, cProxy * 1000, wanted1, wanted2);
        check(A->proxyState == 2 && pw == 960 && ph == 540 && std::fabs(lProxy - lFull) < 3 && PERF(worst < 0.03) && !wanted1 && wanted2,
              "proxy da previa (feito em segundo plano, mesma imagem)", b);
        // the rest of the selftest compares against the original: forget the proxies
        for (auto& m : ed->store.items) { m->proxyState = 0; m->proxyPath.clear(); }
    }

    // ---- shader effects: the shipped ones compile, a custom one applies, errors are reported, edits reload
    if (Media* A = findMedia(ed->store, "a_")) {
        gpu.effectsDir = effectsFolder();
        gpu.effects.clear();
        gpu.reloadEffects();
        std::string shipped;
        int shippedOk = 0;
        for (auto& e : gpu.effects) { shipped += e.name + (e.ok() ? " ok, " : " ERRO, "); if (e.ok()) shippedOk++; }
        check(shippedOk >= 3 && shippedOk == (int)gpu.effects.size(), "efeitos que vem com o Corte compilam", shipped);
        // a scratch folder with an "invert" effect and a broken one
        std::wstring fdir = outDir + S + L"effects_test";
        plat::makeDir(fdir);
        auto writeFile = [&](const std::wstring& name, const char* code) {
            FILE* f = plat::open(fdir + S + name, "wb");
            if (f) { fputs(code, f); fclose(f); }
        };
        writeFile(L"negativo.hlsl", "float3 effect(float3 c, float2 uv) { return lerp(c, 1 - c, amount); }\n");
        writeFile(L"quebrado.hlsl", "float3 effect(float3 c, float2 uv) { return c * nao_existe; }\n");
        gpu.effectsDir = fdir;
        gpu.effects.clear();
        gpu.reloadEffects();
        const Effect* neg = gpu.effect("negativo");
        const Effect* bad = gpu.effect("quebrado");
        Engine eng4;
        eng4.init(gpu, ed->store);
        Media* E = findMedia(ed->store, "e_");   // frame 10 is a dark flat gray: its negative is light
        Project Q;
        Q.width = 320; Q.height = 240; Q.fps = 60;
        int id = edit::addClip(Q, E ? *E : *A, 0, 0);
        const double tt = 10.5 / 60;
        eng4.render(Q, tt);
        double l0 = avgLuma(gpu, eng4.comp);
        Q.find(id)->fx.effect = "negativo";
        eng4.render(Q, tt);
        double l1 = avgLuma(gpu, eng4.comp);
        Q.find(id)->fx.effectAmount = 0.5f;
        eng4.render(Q, tt);
        double lHalf = avgLuma(gpu, eng4.comp);
        // edit the file: amount ignored, plain black; the reload picks it up
        Sleep(20);
        writeFile(L"negativo.hlsl", "float3 effect(float3 c, float2 uv) { return float3(0, 0, 0); }\n");   // (GLSL has no int -> float3)
        plat::touch(fdir + S + L"negativo.hlsl");   // make sure the date moves even within the same clock tick
        bool reloaded = gpu.reloadEffects();
        eng4.render(Q, tt);
        double lBlack = avgLuma(gpu, eng4.comp);
        // saved with a name that has a space
        Q.find(id)->fx.effect = "aberracao cromatica";
        std::wstring pp = outDir + S + L"efeito.corte";
        std::string e2;
        Project L;
        bool rt = saveProject(Q, ed->store, pp, e2) && loadProject(L, ed->store, pp, e2) && L.find(id) &&
                  L.find(id)->fx.effect == "aberracao cromatica" && L.find(id)->fx.effectAmount == 0.5f;
        eng4.reset();
        char b[256];
        snprintf(b, sizeof(b), "luma %.1f -> negativo %.1f, metade %.1f, editado (preto) %.1f, recarregou %d; quebrado: %s; salvo/aberto %d",
                 l0, l1, lHalf, lBlack, reloaded, bad && !bad->error.empty() ? bad->error.substr(0, 60).c_str() : "?", rt);
        check(neg && neg->ok() && l0 < 60 && std::fabs(l1 - (255 - l0)) < 6 && std::fabs(lHalf - 127.5) < 6 && reloaded && lBlack < 1 && bad &&
                  !bad->ok() && !bad->error.empty() && rt,
              "efeito em shader (aplica, intensidade, recarrega ao editar, mostra erro)", b);
        gpu.effectsDir = effectsFolder();
        gpu.effects.clear();
        gpu.reloadEffects();
    }

    // ---- J/K/L, markers, autosave (on a scratch copy of the editor state, main timeline untouched)
    {
        Media* A = findMedia(ed->store, "a_");
        Project keep = ed->proj;
        double keepPh = ed->playhead;
        if (A) {
            ed->proj = Project{};
            ed->proj.fps = 60;
            edit::addClip(ed->proj, *A, 0, 0);
            ed->playhead = 3.0;
            ed->shuttle(1); double r1 = ed->playRate;
            ed->shuttle(1); double r2 = ed->playRate;
            ed->shuttle(1); double r3 = ed->playRate;
            ed->shuttle(-1); double r4 = ed->playRate;
            ed->shuttle(-1); double r5 = ed->playRate;
            double p0 = ed->playhead;
            RenderTarget rt;
            rt.ensure(gpu, 1600, 900);
            Input in;
            in.mx = in.my = -100;
            double w0 = nowSec();
            while (nowSec() - w0 < 0.25) { ed->frame(in, &rt, 1600, 900, 1.0f); in.endFrame(); Sleep(8); }
            double p1 = ed->playhead;
            in.keys.push_back('K');
            ed->frame(in, &rt, 1600, 900, 1.0f);
            in.endFrame();
            char b[160];
            snprintf(b, sizeof(b), "L,L,L = %gx; J,J = %gx; em 0,25 s foi de %.2f pra %.2f s; K pausou: %d", r3, r5, p0, p1, !ed->playing);
            check(r1 == 1 && r2 == 2 && r3 == 4 && r4 == -1 && r5 == -2 && p1 < p0 - 0.3 && !ed->playing, "J/K/L (tras, pausa, frente, acelerar)", b);
            // markers: M at 2 s and 5 s, Down jumps to them, they survive save/load, M again removes
            ed->playhead = 2.0; ed->toggleMarker();
            ed->playhead = 5.0; ed->toggleMarker();
            ed->playhead = 0.5;
            in.keys.push_back(VK_DOWN);
            ed->frame(in, &rt, 1600, 900, 1.0f);
            in.endFrame();
            double jumped = ed->playhead;
            gpu.savePNG(rt, outDir + S + L"ui_marcadores.png");
            std::wstring mp = outDir + S + L"marcadores.corte";
            std::string e2;
            Project L;
            bool ok = saveProject(ed->proj, ed->store, mp, e2) && loadProject(L, ed->store, mp, e2);
            ed->playhead = 2.0; ed->toggleMarker();
            snprintf(b, sizeof(b), "seta pra baixo de 0,5 -> %.2f s; salvo/aberto: %zu marcadores; depois de tirar um: %zu", jumped,
                     L.markers.size(), ed->proj.markers.size());
            check(std::fabs(jumped - 2.0) < 1e-6 && ok && L.markers.size() == 2 && ed->proj.markers.size() == 1, "marcadores (M)", b);
            // autosave: written with unsaved changes, removed once the project is saved
            ed->autosaveFile = outDir + S + L"autosave_test.corte";
            plat::removeFile(ed->autosaveFile);
            ed->autosaveTick(true);
            bool written = plat::exists(ed->autosaveFile);
            Project R;
            bool loads = loadProject(R, ed->store, ed->autosaveFile, e2) && R.clips.size() == ed->proj.clips.size();
            ed->saveTo(outDir + S + L"salvo.corte");
            ed->autosaveTick(true);
            bool gone = !plat::exists(ed->autosaveFile);
            ed->autosaveFile.clear();
            snprintf(b, sizeof(b), "gravado %d, abre %d, apagado depois de salvar %d", written, loads, gone);
            check(written && loads && gone, "salvamento automatico", b);
        }
        ed->proj = keep;
        ed->playhead = keepPh;
        ed->playRate = 1;
    }

    // ---- timeline
    Project& P = ed->proj;
    int a = ed->addToTimeline(A->id, 0, 0);
    int b = ed->addToTimeline(B->id, 1, 2.0);
    int c = ed->addToTimeline(C->id, 2, 1.0);
    int d = ed->addToTimeline(D->id, 3, 4.0);
    if (Clip* cb = P.find(b)) { cb->fx.scale = 0.5f; cb->fx.posX = 0.22f; cb->fx.posY = -0.22f; cb->fx.fadeIn = 0.5f; }
    if (Clip* cd = P.find(d)) { cd->fx.scale = 0.35f; cd->fx.posX = -0.3f; cd->fx.posY = 0.28f; cd->fx.opacity = 0.9f; }
    ed->playhead = 3.0;
    ed->selClip = a;
    ed->splitAtPlayhead();
    int a2 = 0;
    for (auto& cl : P.clips) if (cl.mediaId == A->id && cl.id != a) a2 = cl.id;
    check(P.clips.size() == 5 && a2, "dividir A em 3 s gera 2 clipes", std::to_string(P.clips.size()) + " clipes");
    if (Clip* x = P.find(a2)) { x->fx.saturation = 0; x->fx.contrast = 1.2f; }
    check(std::fabs(P.duration() - 9) < 1e-6, "duracao da timeline 9 s", std::to_string(P.duration()));
    {
        Project tmp = P;
        edit::overwrite(tmp, 1, 3.0, 4.0, 0);
        int n = 0;
        for (auto& cl : tmp.clips) if (cl.track == 1) n++;
        check(n == 2, "sobrescrever no meio de um clipe divide em 2");
        edit::remove(tmp, a, true);
        const Clip* r = tmp.find(a2);
        check(r && std::fabs(r->start) < 1e-9, "ripple delete puxa o clipe seguinte");
    }
    ed->undo();
    check(P.clips.size() == 4, "desfazer a divisao");
    ed->redo();
    check(P.clips.size() == 5, "refazer a divisao");
    if (Clip* x = P.find(a2)) { x->fx.saturation = 0; x->fx.contrast = 1.2f; }

    // ---- composite frames
    double lumas[4];
    const double times[4] = {1.0, 2.5, 4.5, 6.5};
    for (int i = 0; i < 4; i++) {
        double s = nowSec();
        ed->eng.render(P, times[i]);
        double el = nowSec() - s;
        lumas[i] = avgLuma(gpu, ed->eng.comp);
        char name[64];
        snprintf(name, sizeof name, "frame_%.1fs.png", times[i]);
        gpu.savePNG(ed->eng.comp, outDir + S + widen(name));
        char bb[96];
        snprintf(bb, sizeof(bb), "luma media %.1f, %.1f ms", lumas[i], el * 1000);
        check(lumas[i] > 20, ("frame composto em " + std::to_string(times[i]).substr(0, 3) + " s").c_str(), bb);
    }

    // ---- simulated playback over the whole timeline (cuts + prefetch), worst frame time
    {
        ed->eng.reset();
        ed->eng.render(P, 0);
        double worst = 0, worstAt = 0, sum = 0;
        int n = 0;
        for (double t = 0; t < P.duration(); t += 1.0 / 60) {
            double s = nowSec();
            ed->eng.prefetch(P, t, 1.5);
            ed->eng.render(P, t);
            double el = nowSec() - s;
            if (el > worst) { worst = el; worstAt = t; }
            sum += el; n++;
            Sleep(1);   // let the prefetch worker breathe like a real 60 Hz frame would
        }
        char bb[160];
        snprintf(bb, sizeof(bb), "media %.2f ms, pior %.1f ms em %.2f s, decoders: %zu (sync %d, async %d)", sum / n * 1000,
                 worst * 1000, worstAt, ed->eng.decoderCount(), ed->eng.opensSync, ed->eng.opensAsync);
        check(PERF(worst < 1.0 / 30), "play sem engasgo nos cortes (pior frame < 33 ms)", bb);
    }

    // ---- audio mix
    {
        std::vector<float> buf(4800 * 2);
        ed->eng.mix(P, 1.5, 4800, buf.data());
        double r1 = rms(buf);
        ed->eng.mix(P, 8.0, 4800, buf.data());
        double r2 = rms(buf);
        P.muted[0] = P.muted[1] = P.muted[2] = true;
        ed->eng.mix(P, 1.5, 4800, buf.data());
        double r3 = rms(buf);
        P.muted[0] = P.muted[1] = P.muted[2] = false;
        char bb[96];
        snprintf(bb, sizeof(bb), "rms %.3f / silencio %.5f / mudo %.5f", r1, r2, r3);
        check(r1 > 0.05 && r2 < 1e-4 && r3 < 1e-4, "mix de audio (som, silencio, trilhas mudas)", bb);
    }

    // ---- UI screenshots
    {
        RenderTarget rt;
        rt.ensure(gpu, 1600, 900);
        Input in;
        in.mx = in.my = -100;
        ed->playhead = 2.5;
        ed->selClip = b;
        ed->frame(in, &rt, 1600, 900, 1.0f);
        ed->fitZoom();
        double s = nowSec();
        ed->frame(in, &rt, 1600, 900, 1.0f);
        double el = nowSec() - s;
        gpu.savePNG(rt, outDir + S + L"ui_clipe.png");
        ed->selClip = 0;
        ed->frame(in, &rt, 1600, 900, 1.0f);
        // the project panel's export section runs the size estimate in the background, frame by frame
        double w0 = nowSec(), worstUi = 0;
        while (ed->est.working() && nowSec() - w0 < (gNoPerf ? 240 : 15)) {
            double f0 = nowSec();
            ed->frame(in, &rt, 1600, 900, 1.0f);
            worstUi = std::max(worstUi, nowSec() - f0);
            Sleep(4);
        }
        ed->frame(in, &rt, 1600, 900, 1.0f);
        gpu.savePNG(rt, outDir + S + L"ui_projeto.png");
        char eb[96];
        snprintf(eb, sizeof(eb), "~%.2f MB em %.2f s, pior frame da UI %.0f ms", ed->est.mb, nowSec() - w0, worstUi * 1000);
        check(ed->est.mb > 0 && PERF(worstUi < 0.1), "painel mostra o tamanho estimado (calculado com a janela viva)", eb);
        char bb[64];
        snprintf(bb, sizeof(bb), "%.2f ms, %zu vertices", el * 1000, ed->ui.v.size());
        check(true, "UI renderizada", bb);
        // simulate a mouse click on the timeline ruler at 4 s (scrub)
        float x = 96 + 4.0f * ed->pps - ed->scrollX;
        float rulerY = 900 - clampv(900 * 0.40f, 230.f, 440.f) + 34 + 12;
        in.mx = x; in.my = rulerY;
        in.down[0] = in.pressed[0] = true;
        ed->frame(in, &rt, 1600, 900, 1.0f);
        in.endFrame();
        in.down[0] = false; in.released[0] = true;
        ed->frame(in, &rt, 1600, 900, 1.0f);
        in.endFrame();
        check(std::fabs(ed->playhead - 4.0) < 0.05, "clique na régua move o playhead", std::to_string(ed->playhead));
        // playhead magnet: drag along the ruler past the clip that starts at 4.0 s
        {
            auto xAt = [&](double t) { return 96 + (float)(t * ed->pps) - ed->scrollX; };
            double edge = -1;
            for (auto& c : ed->proj.clips) if (std::fabs(c.start - 4.0) < 0.02) edge = c.start;
            auto dragTo = [&](float mx, bool alt) {
                in.mx = mx; in.my = rulerY; in.alt = alt;
                in.down[0] = in.pressed[0] = true;
                ed->frame(in, &rt, 1600, 900, 1.0f);
                in.endFrame();
                in.down[0] = true;
                ed->frame(in, &rt, 1600, 900, 1.0f);   // still holding: Drag::Scrub
                double ph = ed->playhead;
                in.endFrame();
                in.down[0] = false; in.released[0] = true;
                ed->frame(in, &rt, 1600, 900, 1.0f);
                in.endFrame();
                in.alt = false;
                return ph;
            };
            double phNear = dragTo(xAt(edge) + 5, false);
            double phAway = dragTo(xAt(edge) + 20, false);
            double phAlt = dragTo(xAt(edge) + 5, true);
            char sb[128];
            snprintf(sb, sizeof(sb), "corte em %.3f s: a 5 px -> %.3f, a 20 px -> %.3f, a 5 px com Alt -> %.3f", edge, phNear,
                     phAway, phAlt);
            check(edge > 0 && phNear == edge && phAway > edge + 0.05 && phAlt > edge, "playhead gruda nos cortes ao arrastar (e solta)", sb);
        }
        // right-click menu over a clip on the tracks
        {
            float tracksY = rulerY + 12;
            float trackH = clampv((900 - tracksY - 6) / ed->proj.tracks, 30.f, 72.f);
            const Clip* target = nullptr;
            for (auto& c : ed->proj.clips) if (c.start <= 2.0 && c.end() >= 3.0) { target = &c; break; }
            int targetId = target ? target->id : 0;
            float cx = 96 + 2.5f * ed->pps - ed->scrollX;
            float cy = target ? tracksY + (ed->proj.tracks - 1 - target->track) * trackH + trackH / 2 : 0;
            auto click = [&](int b, float mx, float my) {
                in.mx = mx; in.my = my;
                in.down[b] = in.pressed[b] = true;
                ed->frame(in, &rt, 1600, 900, 1.0f);
                in.endFrame();
                in.down[b] = false; in.released[b] = true;
                ed->frame(in, &rt, 1600, 900, 1.0f);
                in.endFrame();
            };
            ed->selClip = 0;
            click(1, cx, cy);
            bool opened = ed->menuOpen && ed->menuClip == targetId && ed->selClip == targetId;
            in.mx = cx + 30; in.my = ed->menuRect.b() - 13;   // hover the last item (Exportar frame)
            ed->frame(in, &rt, 1600, 900, 1.0f);
            gpu.savePNG(rt, outDir + S + L"ui_menu.png");
            Rect mr = ed->menuRect;
            // a left click outside only closes it (doesn't scrub or deselect)
            double ph0 = ed->playhead;
            click(0, 96 + 6.0f * ed->pps - ed->scrollX, rulerY);
            bool closedOutside = !ed->menuOpen && ed->playhead == ph0;
            // Esc closes it and keeps the selection
            click(1, cx, cy);
            bool reopened = ed->menuOpen;
            in.keys.push_back(VK_ESCAPE);
            ed->frame(in, &rt, 1600, 900, 1.0f);
            in.endFrame();
            bool escClosed = !ed->menuOpen && ed->selClip == targetId;
            // clicking the item closes the menu (no window here, so no save dialog)
            click(1, cx, cy);
            click(0, ed->menuRect.x + 40, ed->menuRect.b() - 13);
            bool itemClosed = !ed->menuOpen;
            char mb[160];
            snprintf(mb, sizeof(mb), "abriu %d (clipe %d), menu %.0fx%.0f, clique fora %d, Esc %d, item %d", (int)opened,
                     ed->menuClip, mr.w, mr.h, (int)(closedOutside && reopened), (int)escClosed, (int)itemClosed);
            check(target && opened && closedOutside && reopened && escClosed && itemClosed,
                  "botao direito na faixa abre o menu (Clipe + Frame)", mb);
        }
    }

    // ---- export the frame under the playhead (menu > Frame > Exportar frame)
    {
        double ls[2] = {-1, -1};
        int iw[2] = {}, ih[2] = {};
        const wchar_t* names[2] = {L"frame_2.5s.png", L"frame_2.5s.jpg"};
        bool ok = true;
        for (int i = 0; i < 2; i++) {
            std::wstring fp = outDir + S + names[i];
            ok = ed->exportFrame(2.5, fp) && ok;
            ViewRef img;
            std::string e;
            if (gpu.loadImage(fp, img, iw[i], ih[i], e)) {   // draw it back into a target to measure it
                RenderTarget t2;
                t2.ensure(gpu, iw[i], ih[i]);
                gpu.clear(t2, 0, 0, 0);
                LayerParams lp;
                lp.x0 = 0; lp.y0 = 0; lp.x1 = (float)iw[i]; lp.y1 = (float)ih[i];
                lp.mode = 1;
                gpu.drawLayer(t2, raw(img), nullptr, lp);
                gpu.unbind();
                ls[i] = avgLuma(gpu, t2);
            }
        }
        char fb[160];
        snprintf(fb, sizeof(fb), "png %dx%d luma %.1f, jpg %dx%d luma %.1f, preview %.1f", iw[0], ih[0], ls[0], iw[1], ih[1],
                 ls[1], lumas[1]);
        check(ok && iw[0] == P.width && ih[0] == P.height && iw[1] == P.width && std::fabs(ls[0] - lumas[1]) < 2 &&
                  std::fabs(ls[1] - lumas[1]) < 3,
              "exportar frame salva PNG e JPG iguais ao preview", fb);
    }

    // ---- save / load
    {
        std::wstring pp = outDir + S + L"teste.corte";
        bool ok = ed->saveTo(pp);
        size_t n = P.clips.size();
        Project copy = P;
        ok = ok && ed->openFrom(pp);
        bool same = P.clips.size() == n;
        for (auto& cl : copy.clips) {
            const Clip* o = P.find(cl.id);
            if (!o || std::fabs(o->start - cl.start) > 1e-6 || std::fabs(o->out - cl.out) > 1e-6 ||
                std::fabs(o->fx.scale - cl.fx.scale) > 1e-4)
                same = false;
        }
        check(ok && same, "salvar e reabrir projeto (.corte)");
    }

    // ---- export
    std::wstring outMp4 = outDir + S + L"export.mp4";
    double estMB = -1, estSec = 0;
    {   // size estimate first, like the export panel does before you hit Exportar
        SizeEstimator est;
        est.init(gpu, ed->store);
        uint64_t h = 0x1234;
        double t0 = nowSec(), worst = 0;
        while (nowSec() - t0 < 20) {
            double s0 = nowSec();
            est.update(P, h, 0.004);
            worst = std::max(worst, nowSec() - s0);
            if (!est.working()) break;
            Sleep(1);
        }
        estMB = est.mb;
        estSec = est.lastRunSec;
        est.shutdown();
        char bb[96];
        snprintf(bb, sizeof(bb), "~%.2f MB em %.2f s, maior passo %.0f ms", estMB, estSec, worst * 1000);
        check(estMB > 0 && PERF(worst < 0.1), "estimativa de tamanho calculada sem travar a janela", bb);
    }
    {
        std::string e2;
        bool ok = ed->exporter.begin(gpu, ed->eng, P, outMp4, e2);
        check(ok, "export iniciou", ok ? std::to_string(ed->exporter.kbps) + " kbps" : e2);
#ifdef CORTE_D3D11
        check(ok && ed->exporter.gpuInput, "export direto da GPU pro encoder (sem passar pela RAM)");
#endif
        if (ok) {
            double worstStep = 0;
            bool sawFinalizing = false;
            for (;;) {
                double s0 = nowSec();
                bool more = ed->exporter.step(0.030);
                worstStep = std::max(worstStep, nowSec() - s0);
                sawFinalizing |= ed->exporter.finalizing;
                if (!more) break;
            }
            char sb[96];
            snprintf(sb, sizeof(sb), "maior passo %.0f ms", worstStep * 1000);
            check(sawFinalizing && PERF(worstStep < 0.25), "export nao trava a janela (finalizar em segundo plano)", sb);
            char bb[96];
            snprintf(bb, sizeof(bb), "%d frames em %.2f s = %.0f fps", ed->exporter.total, ed->exporter.elapsed,
                     ed->exporter.total / std::max(1e-6, ed->exporter.elapsed));
            check(ed->exporter.done, "export concluido", ed->exporter.done ? bb : ed->exporter.error);
            double realMB = std::max(0LL, plat::fileSize(outMp4)) / (1024.0 * 1024.0);
            char eb[96];
            snprintf(eb, sizeof(eb), "estimado %.2f MB, real %.2f MB", estMB, realMB);
            check(realMB > 0 && std::fabs(estMB - realMB) < 0.25 * realMB, "estimativa de tamanho perto do real (25%)", eb);
        }
    }
    {
        std::string e2;
        Media* E = ed->store.import(outMp4, e2);
        for (int i = 0; i < 200 && ed->store.busy(); i++) Sleep(50);
        check(E && E->width == 1920 && E->height == 1080 && std::fabs(E->fps - 60) < 0.1, "MP4 exportado: 1080p60",
              E ? std::to_string(E->width) + "x" + std::to_string(E->height) + " " + std::to_string(E->fps) : e2);
        check(E && std::fabs(E->duration - 9) < 0.1, "MP4 exportado: 9 s", E ? std::to_string(E->duration) : "");
        check(E && E->hasAudio && E->audioState == 1, "MP4 exportado tem audio AAC");
        if (E) {
            VideoDecoder dec;
            if (dec.open(gpu, ed->store.manager(), E->path, e2) && dec.frameAt(2.5)) {
                RenderTarget rt;
                rt.ensure(gpu, 1920, 1080);
                gpu.clear(rt, 0, 0, 0);
                LayerParams lp;
                lp.x0 = 0; lp.y0 = 0; lp.x1 = 1920; lp.y1 = 1080;
                lp.u1 = dec.cropU; lp.v1 = dec.cropV;
                lp.bt601 = dec.bt601; lp.fullRange = dec.fullRange;
                gpu.drawLayer(rt, dec.srvY(), dec.srvUV(), lp);
                double l = avgLuma(gpu, rt);
                gpu.savePNG(rt, outDir + S + L"export_frame_2.5s.png");
                char bb[64];
                snprintf(bb, sizeof(bb), "luma %.1f vs preview %.1f", l, lumas[1]);
                check(std::fabs(l - lumas[1]) < 6, "frame exportado igual ao preview", bb);
            } else {
                check(false, "decodificar o MP4 exportado", e2);
            }
        }
    }

    // ---- export through RAM: the fallback when the encoder won't take GPU textures must keep working
    {
        std::wstring ramMp4 = outDir + S + L"export_ram.mp4";
        std::string e2;
        ed->exporter.allowGpuInput = false;
        bool ok = ed->exporter.begin(gpu, ed->eng, P, ramMp4, e2, 3.0);
        if (ok) while (ed->exporter.step(0.030)) {}
        ed->exporter.allowGpuInput = true;
        double l = -1;
        VideoDecoder dec;
        if (ok && ed->exporter.done && dec.open(gpu, ed->store.manager(), ramMp4, e2) && dec.frameAt(2.5)) {
            RenderTarget rt;
            rt.ensure(gpu, 1920, 1080);
            gpu.clear(rt, 0, 0, 0);
            LayerParams lp;
            lp.x0 = 0; lp.y0 = 0; lp.x1 = 1920; lp.y1 = 1080;
            lp.u1 = dec.cropU; lp.v1 = dec.cropV;
            lp.bt601 = dec.bt601; lp.fullRange = dec.fullRange;
            gpu.drawLayer(rt, dec.srvY(), dec.srvUV(), lp);
            l = avgLuma(gpu, rt);
        }
        char bb[96];
        snprintf(bb, sizeof(bb), "%s, luma %.1f vs preview %.1f", ok && !ed->exporter.gpuInput ? "pela RAM" : "?", l,
                 lumas[1]);
        check(ok && !ed->exporter.gpuInput && std::fabs(l - lumas[1]) < 6, "export reserva pela RAM continua certo", bb);
    }

    // ---- M2 timeline screenshot: crossfade + slow motion piece, audio unlinked, filmstrips
    {
        Media* A = findMedia(ed->store, "a_");
        Media* B = findMedia(ed->store, "b_");
        if (A && B) {
            Project Q;
            Q.width = 1920; Q.height = 1080; Q.fps = 60; Q.formatLocked = true;
            int a1 = edit::addClip(Q, *A, 1, 0);
            int a2 = edit::split(Q, a1, 3.0);
            Q.find(a2)->xfade = 1.0f;
            edit::setSpeed(Q, a2, 0.5);
            edit::unlinkAudio(Q, a1);
            edit::addClip(Q, *B, 2, 1.0);
            ed->proj = Q;
            ed->selClip = a2;
            ed->playhead = 3.0;
            ed->fitZoom();
            RenderTarget rt;
            rt.ensure(gpu, 1600, 900);
            Input in;
            in.mx = in.my = -100;
            double t0 = nowSec();
            do {
                ed->frame(in, &rt, 1600, 900, 1.0f);
                Sleep(4);
            } while ((ed->strips.working() || !B->stripDone) && nowSec() - t0 < 20);
            ed->frame(in, &rt, 1600, 900, 1.0f);
            gpu.savePNG(rt, outDir + S + L"ui_m2.png");
            const Clip* c2 = ed->proj.find(a2);
            char b[128];
            snprintf(b, sizeof(b), "duracao %.1f s, pedaco lento %.1f s, trilhas %d", ed->proj.duration(), c2 ? c2->length() : 0,
                     ed->proj.tracks);
            check(c2 && std::fabs(c2->length() - 6) < 1e-6 && B->stripDone, "timeline do M2 desenhada (ui_m2.png)", b);
        }
    }

    ed->shutdown();
    logf("RESULTADO: %d ok, %d falhas (%.1f s)", gPass, gFail, nowSec() - tStart);
    return gFail ? 1 : 0;
}
