// corte.exe --bench <video> <pasta-de-saida>
// Measures, on a real clip and without a window, the two things that hurt interactivity:
//  - scrub: how long each UI frame spends decoding while the playhead is dragged / clicked around;
//  - export: the longest single step the UI thread is blocked, how long "100%" takes to really finish,
//    and the peak memory (a runaway encoder queue shows up there).
#include "editor.h"
#ifdef _WIN32
#include <psapi.h>
#endif
#include <random>

namespace {

struct Stats {
    double sum = 0, worst = 0;
    int n = 0, slow = 0;   // slow: frames over 12 ms (would visibly drop/lag on a 60-240 Hz screen)
    void add(double dt) {
        sum += dt; n++;
        worst = std::max(worst, dt);
        if (dt > 0.012) slow++;
    }
};

#ifdef _WIN32
double peakMB() {
    PROCESS_MEMORY_COUNTERS pmc{sizeof(pmc)};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
    return pmc.PeakPagefileUsage / 1048576.0;
}
#else
static double statusKB(const char* key) {   // /proc/self/status line, in kB
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    double v = 0;
    size_t n = strlen(key);
    while (fgets(line, sizeof line, f))
        if (strncmp(line, key, n) == 0) v = atof(line + n + 1);
    fclose(f);
    return v;
}
double peakMB() { return statusKB("VmHWM") / 1024.0; }
#endif

// One UI frame at 240 Hz: render the preview (blocking like before, or interactive like now), then wait
// out the rest of the 4.17 ms like vsync would. Only the render call counts as UI time.
bool gProxy = false;

bool previewFrame(Editor& ed, double t, bool interactive, Stats& st) {
    double t0 = nowSec();
    double ft = std::floor(t * ed.proj.fps + 1e-6) / ed.proj.fps;
    bool exact = ed.eng.render(ed.proj, ft, interactive, gProxy);
    double dt = nowSec() - t0;
    st.add(dt);
    while (nowSec() - t0 < 1.0 / 240) std::this_thread::yield();
    return exact;
}

void scrubRun(Editor& ed, double dur, bool interactive) {
    const char* mode = gProxy ? "com proxy" : (interactive ? "novo (seek em segundo plano)" : "antigo (bloqueante)");
    ed.eng.reset();
    // 1) drag backward then forward, the timeline moving 1/24 s per frame (~10 s of video per second at 240 Hz)
    Stats drag;
    int approx = 0;
    double a = std::min(dur - 1, 60.0), b = std::max(0.0, a - 20);
    for (double t = a; t > b; t -= 1.0 / 24) if (!previewFrame(ed, t, interactive, drag)) approx++;
    for (double t = b; t < a; t += 1.0 / 24) if (!previewFrame(ed, t, interactive, drag)) approx++;
    double s0 = nowSec();
    int settle = 0;
    while (!previewFrame(ed, a, interactive, drag) && settle < 5000) settle++;
    double dragSettle = nowSec() - s0;
    // 2) clicks at random spots on the ruler: time until the exact frame is on screen
    Stats click;
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> U(0, dur - 0.1);
    double sumSettle = 0, worstSettle = 0;
    for (int k = 0; k < 20; k++) {
        double t = U(rng);
        s0 = nowSec();
        int f = 0;
        while (!previewFrame(ed, t, interactive, click) && f < 5000) f++;
        double w = nowSec() - s0;
        sumSettle += w;
        worstSettle = std::max(worstSettle, w);
    }
    logf("scrub %s:", mode);
    logf("  arrastar: %d frames da UI, media %.2f ms, pior %.1f ms, %d frames > 12 ms (%d com frame aproximado);"
         " ao soltar, frame exato em %.0f ms",
         drag.n, drag.sum / drag.n * 1000, drag.worst * 1000, drag.slow, approx, dragSettle * 1000);
    logf("  clique na regua: pior frame da UI %.1f ms; frame exato na tela em %.0f ms em media (pior %.0f ms)",
         click.worst * 1000, sumSettle / 20 * 1000, worstSettle * 1000);
    logf("  seeks em segundo plano: %d", ed.eng.seeksAsync);
}

}  // namespace

double privateMB() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{sizeof(pmc)};
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc));
    return pmc.PrivateUsage / 1048576.0;
#else
    return statusKB("RssAnon") / 1024.0;
#endif
}

// --bench <arquivo> <saida> audio: RAM and speed of the audio path on a long file
int benchAudio(const std::wstring& file, const std::wstring& outDir) {
    plat::makeDir(outDir);
    logInit(outDir + std::wstring(1, plat::kSep) + L"bench_audio.log");
    Gpu gpu;
    std::string err;
    if (!gpu.init(nullptr, 1.0f, err)) { logf("GPU falhou: %s", err.c_str()); return 2; }
    auto ed = std::make_unique<Editor>();
    if (!ed->init(gpu, nullptr, err)) { logf("editor falhou: %s", err.c_str()); return 2; }
    double before = privateMB(), t0 = nowSec(), peakDuring = before;
    ed->importFiles({file});
    while (ed->store.busy() && nowSec() - t0 < 600) { peakDuring = std::max(peakDuring, privateMB()); Sleep(20); }
    double decodeS = nowSec() - t0, after = privateMB();
    if (ed->store.items.empty() || !ed->store.items[0]->pcm) { logf("import falhou"); return 1; }
    Media& m = *ed->store.items[0];
    double secs = m.audioFrames() / (double)kRate;
    logf("%s: %.1f min de audio decodificados em %.1f s", m.name.c_str(), secs / 60, decodeS);
    logf("RAM privada: antes %.0f MB, pico durante %.0f MB, depois %.0f MB (cache em disco %.0f MB; em RAM float seria %.0f MB)",
         before, peakDuring, after, m.audioFrames() * 4 / 1048576.0, m.audioFrames() * 8 / 1048576.0);
    int id = edit::addClip(ed->proj, m, 0, 0);
    std::vector<float> buf(4800 * 2);
    std::mt19937 rng(3);
    std::uniform_real_distribution<double> U(0, secs - 1);
    double worst = 0, sum = 0;
    for (int i = 0; i < 300; i++) {
        double s0 = nowSec();
        ed->eng.mix(ed->proj, U(rng), 4800, buf.data());
        double dt = nowSec() - s0;
        worst = std::max(worst, dt); sum += dt;
    }
    logf("mix de 100 ms em pontos aleatorios: media %.3f ms, pior %.2f ms", sum / 300 * 1000, worst * 1000);
    // a 10-minute piece in slow motion keeping the pitch
    Clip* c = ed->proj.find(id);
    c->in = secs / 2; c->out = std::min(secs, secs / 2 + 600); c->speed = 0.5;
    double s0 = nowSec(), b0 = privateMB();
    ed->eng.mix(ed->proj, 10.0, 4800, buf.data(), true);
    logf("trecho de %.0f min em 0,5x mantendo o tom: esticado em %.1f s, RAM privada %.0f -> %.0f MB", (c->out - c->in) / 60,
         nowSec() - s0, b0, privateMB());
    ed->shutdown();
    return 0;
}

int bench(const std::wstring& video, const std::wstring& outDir, bool exportOnly) {
    plat::makeDir(outDir);
    logInit(outDir + std::wstring(1, plat::kSep) + L"bench.log");
    logf("Corte bench: %s", narrow(video).c_str());
    Gpu gpu;
    std::string err;
    if (!gpu.init(nullptr, 1.0f, err)) { logf("GPU falhou: %s", err.c_str()); return 2; }
    auto ed = std::make_unique<Editor>();
    if (!ed->init(gpu, nullptr, err)) { logf("editor falhou: %s", err.c_str()); return 2; }
    ed->importFiles({video});
    for (int i = 0; i < 1200 && ed->store.busy(); i++) Sleep(50);
    if (ed->store.items.empty()) { logf("import falhou"); return 1; }
    Media& m = *ed->store.items[0];
    edit::addClip(ed->proj, m, 0, 0);
    double dur = ed->proj.duration();
    logf("projeto %dx%d @ %.2f, %.1f s", ed->proj.width, ed->proj.height, ed->proj.fps, dur);

    if (!exportOnly) {
        // playback at the project's fps in real time: UI-thread time per frame (decode + composite)
        for (int pass = 0; pass < 2; pass++) {
            ed->eng.reset();
            Stats play;
            double fpsP = ed->proj.fps, len = std::min(dur - 0.1, 20.0);
            int late = 0;
            double w0 = nowSec();
            for (int i = 0; i < (int)(len * fpsP); i++) {
                double t = i / fpsP;
                while (nowSec() - w0 < t) std::this_thread::yield();
                double s0 = nowSec();
                ed->eng.prefetch(ed->proj, t, 1.5);
                ed->eng.render(ed->proj, t);
                gpu.unbind();
                double dt = nowSec() - s0;
                play.add(dt);
                if (dt > 1.0 / fpsP) late++;
            }
            logf("play %s: media %.2f ms por frame, pior %.1f ms, %d de %d frames passaram de %.1f ms", pass ? "(2a vez)" : "",
                 play.sum / play.n * 1000, play.worst * 1000, late, play.n, 1000 / fpsP);
        }
        scrubRun(*ed, dur, false);
        scrubRun(*ed, dur, true);
        // same scrub on a proxy (made here, timed)
        ProxyMaker pm;
        pm.init(gpu, ed->store, outDir + std::wstring(1, plat::kSep) + L"proxies");
        double p0 = nowSec();
        while (m.proxyState != 2 && m.proxyState != -1 && nowSec() - p0 < 600) { pm.update(2, 0.004); Sleep(1); }
        pm.shutdown();
        logf("proxy: %s em %.1f s (%.1f MB)", m.proxyState == 2 ? "pronto" : "FALHOU", nowSec() - p0,
             std::max(0LL, plat::fileSize(m.proxyPath)) / 1048576.0);
        if (m.proxyState == 2) {
            gProxy = true;
            scrubRun(*ed, dur, true);
            gProxy = false;
        }
        m.proxyState = 0;
    }
    ed->eng.reset();

    // Size estimate, paced like the UI (one update per ~8 ms frame, 4 ms budget each)
    double estMB = -1;
    {
        SizeEstimator est;
        est.init(gpu, ed->store);
        double t0 = nowSec(), worst = 0;
        while (nowSec() - t0 < 60) {
            double s = nowSec();
            est.update(ed->proj, 1, 0.004);
            worst = std::max(worst, nowSec() - s);
            if (!est.working()) break;
            Sleep(4);
        }
        estMB = est.mb;
        logf("estimativa: ~%.1f MB em %.2f s; maior travada da UI %.0f ms", estMB, nowSec() - t0, worst * 1000);
        est.shutdown();
    }

    // Export paced like the UI does it: one step per frame with a 30 ms budget.
    std::wstring out = outDir + std::wstring(1, plat::kSep) + L"bench_export.mp4";
    if (!ed->exporter.begin(gpu, ed->eng, ed->proj, out, err)) { logf("export falhou: %s", err.c_str()); return 1; }
    double t0 = nowSec(), at100 = 0, worstStep = 0;
    int worstAt = 0;
    while (ed->exporter.active) {
        double s = nowSec();
        int f = ed->exporter.frame;
        ed->exporter.step(0.030);
        double dt = nowSec() - s;
        if (dt > worstStep) { worstStep = dt; worstAt = f; }
        if (!at100 && ed->exporter.frame >= ed->exporter.total) at100 = nowSec() - t0;
    }
    double total = nowSec() - t0;
    logf("export: %s em %.2f s; barra chegou a 100%% em %.2f s; espera depois do 100%%: %.2f s",
         ed->exporter.done ? "ok" : ed->exporter.error.c_str(), total, at100, total - at100);
    logf("  maior travada da UI num passo: %.0f ms (no frame %d de %d); pico de memoria %.0f MB", worstStep * 1000,
         worstAt, ed->exporter.total, peakMB());
    if (plat::fileSize(out) > 0) {
        double realMB = plat::fileSize(out) / (1024.0 * 1024.0);
        logf("tamanho: estimado %.1f MB, real %.1f MB (erro %+.0f%%)", estMB, realMB, (estMB / realMB - 1) * 100);
    }
    ed->shutdown();
    return ed->exporter.done ? 0 : 1;
}
