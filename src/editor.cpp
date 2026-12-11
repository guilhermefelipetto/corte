#include "editor.h"
#include <fstream>

// ---------------------------------------------------------------- setup

bool Editor::init(Gpu& g, HWND wnd, std::string& err) {
    gpu = &g;
    hwnd = wnd;
    if (!store.init(g, err)) return false;
    eng.init(g, store);
    est.init(g, store);
    strips.init(g, store);
    g.effectsDir = effectsFolder();
    g.reloadEffects();
    if (!audio.init()) logf("audio: saida de som indisponivel, reproducao sem som");
    mixBuf.resize(AudioOut::kChunk * 2);
    savedHash = hashProject();
    if (hwnd) {   // the real app (not --selftest / --bench)
        std::wstring base = plat::appDataDir();
        std::wstring dir = base + plat::kSep + L"autosave";
        plat::makeDir(dir);
        autosaveFile = dir + plat::kSep + L"autosave_" + std::to_wstring(plat::pid()) + L".corte";
        proxies.init(g, store, base + plat::kSep + L"proxies");
        if (FILE* cf = plat::open(base + plat::kSep + L"config.txt", "rb")) {
            char line[256];
            while (fgets(line, sizeof line, cf))
                if (strncmp(line, "proxy=", 6) == 0) proxyMode = clampv(atoi(line + 6), 0, 2);
            fclose(cf);
        }
    }
    return true;
}

// The shipped effects: effects/ next to the exe, one folder up (dev builds in build_*/), or share/corte/effects
// (Linux install / AppImage). On Windows they are loaded from there. Elsewhere the exe's folder can't be written,
// so they are copied to the user's data folder and loaded from it: each shipped file is copied once, when it first
// shows up (new effects of a new version arrive too), and never again, so edits and deletions stick.
std::wstring effectsFolder() {
    const std::wstring dir = exeDir() + plat::kSep, up = L".." + std::wstring(1, plat::kSep);
    std::wstring shipped;
    for (const std::wstring& c : {dir + L"effects", dir + up + L"effects", dir + up + L"share" + plat::kSep + L"corte" + plat::kSep + L"effects"})
        if (plat::isDir(c)) { shipped = c; break; }
#ifdef _WIN32
    return shipped.empty() ? dir + L"effects" : shipped;
#else
    std::wstring user = plat::appDataDir() + plat::kSep + L"effects";
    bool fresh = !plat::isDir(user);
    if (fresh) plat::makeDir(user);
    // names already handed out; a folder from before this list existed counts its current files as handed out
    std::wstring listPath = user + plat::kSep + L".copiados";
    std::vector<std::string> done;
    if (FILE* f = plat::open(listPath, "rb")) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            std::string n = line;
            while (!n.empty() && (n.back() == '\n' || n.back() == '\r')) n.pop_back();
            if (!n.empty()) done.push_back(n);
        }
        fclose(f);
    } else if (!fresh) {
        for (auto& e : plat::list(user, L".hlsl")) done.push_back(narrow(e.name));
    }
    bool changed = !fresh && !plat::exists(listPath);
    if (!shipped.empty())
        for (auto& e : plat::list(shipped, L".hlsl")) {
            std::string n = narrow(e.name);
            if (std::find(done.begin(), done.end(), n) != done.end()) continue;
            std::wstring to = user + plat::kSep + e.name;
            if (!plat::exists(to)) {
                FILE* in = plat::open(shipped + plat::kSep + e.name, "rb");
                FILE* out = in ? plat::open(to, "wb") : nullptr;
                bool ok = in && out;
                char buf[4096];
                size_t k;
                while (ok && (k = fread(buf, 1, sizeof buf, in)) > 0) ok = fwrite(buf, 1, k, out) == k;
                if (in) fclose(in);
                if (out && fclose(out) != 0) ok = false;
                if (!ok) { plat::removeFile(to); logf("efeito %s: copia falhou", n.c_str()); continue; }
                logf("efeito novo copiado: %s", n.c_str());
            }
            done.push_back(n);
            changed = true;
        }
    if (changed)
        if (FILE* f = plat::open(listPath, "wb")) {
            for (auto& n : done) fprintf(f, "%s\n", n.c_str());
            fclose(f);
        }
    return user;
#endif
}

static std::wstring dirOf(const std::wstring& p) {
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? L"." : p.substr(0, k);
}

void Editor::autosaveTick(bool force) {
    if (autosaveFile.empty()) return;
    if (!force && (nowSec() - lastAutosave < 20 || drag != Drag::None || exporter.active)) return;
    lastAutosave = nowSec();
    uint64_t h = hashProject();
    if (h == savedHash || proj.clips.empty()) {   // nothing that isn't already safe on disk
        if (autosaveHash) { plat::removeFile(autosaveFile); autosaveHash = 0; }
        return;
    }
    if (h == autosaveHash) return;
    std::wstring tmp = autosaveFile + L".tmp";
    std::string err;
    if (!saveProject(proj, store, tmp, err)) { logf("autosave falhou: %s", err.c_str()); return; }
    if (FILE* f = plat::open(tmp, "ab")) {   // where it came from, so recovering keeps the project's own file name
        fprintf(f, "origin path=%s\n", narrow(projectPath).c_str());
        fclose(f);
    }
    if (plat::renameReplace(tmp, autosaveFile)) autosaveHash = h;
}

bool Editor::recoverAutosave() {
    if (autosaveFile.empty() || !hwnd) return false;
    std::wstring dir = dirOf(autosaveFile);
    std::wstring best;
    double bestT = 0;
    std::vector<std::wstring> orphans;
    for (auto& e : plat::list(dir, L".corte")) {
        if (e.name.rfind(L"autosave_", 0) != 0) continue;
        unsigned id = (unsigned)wcstoul(e.name.c_str() + 9, nullptr, 10);
        if (id == plat::pid() || plat::processAlive(id)) continue;   // ours, or that Corte is still open
        std::wstring f = dir + plat::kSep + e.name;
        orphans.push_back(f);
        if (e.mtime > bestT) { bestT = e.mtime; best = f; }
    }
    if (best.empty()) return false;
    std::wstring origin;
    if (FILE* f = plat::open(best, "rb")) {
        char line[4096];
        while (fgets(line, sizeof line, f))
            if (strncmp(line, "origin path=", 12) == 0) {
                std::string o = line + 12;
                while (!o.empty() && (o.back() == '\n' || o.back() == '\r')) o.pop_back();
                origin = widen(o);
            }
        fclose(f);
    }
    std::wstring msg = L"O Corte fechou sem salvar da última vez (" + widen(plat::localTime(bestT)) + L").\n" +
                       (origin.empty() ? std::wstring(L"(projeto sem nome)") : origin) + L"\n\nRecuperar o projeto?";
    bool ok = false;
    if (plat::ask(hwnd, msg, false) == 1 && openFrom(best)) {
        projectPath = origin;
        savedHash = 0;   // still unsaved: closing asks again
        setStatus("Projeto recuperado. Salve com Ctrl+S.");
        ok = true;
    }
    for (auto& f : orphans) plat::removeFile(f);
    return ok;
}

void Editor::shutdown() {
    exporter.cancel();
    while (exporter.finalizing) { exporter.step(0); Sleep(5); }   // let the MP4 finish before MFShutdown
    est.shutdown();
    strips.shutdown();
    proxies.shutdown();
    if (!autosaveFile.empty()) plat::removeFile(autosaveFile);   // normal exit: nothing to recover
    audio.shutdown();
    eng.reset();
    store.shutdown();
}

bool Editor::busy() const {
    return playing || previewPending || exporter.active || est.working() || strips.working() || proxies.working() || drag != Drag::None || store.busy() ||
           nowSec() - statusTime < 4.5;
}

std::wstring Editor::title() const {
    std::wstring name = projectPath.empty() ? L"Sem título" : widen(fileNameOf(projectPath));
    bool dirty = hashProject() != savedHash;
    return L"Corte - " + name + (dirty ? L" *" : L"");
}

bool Editor::confirmClose() {
    if (hashProject() == savedHash || !hwnd) return true;
    int r = plat::ask(hwnd, L"Salvar as alterações do projeto antes de sair?", true);
    if (r < 0) return false;
    if (r == 1) return saveDialog(false);
    return true;
}

uint64_t Editor::hashProject() const {
    uint64_t h = 1469598103934665603ull;
    auto mixb = [&](const void* p, size_t n) {
        const uint8_t* b = (const uint8_t*)p;
        for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    };
    auto mixv = [&](auto v) { mixb(&v, sizeof(v)); };
    mixv(proj.width); mixv(proj.height); mixv(proj.fps); mixv(proj.tracks);
    mixb(proj.hidden, sizeof(proj.hidden)); mixb(proj.muted, sizeof(proj.muted));
    for (double mk : proj.markers) mixv(mk);
    for (auto& c : proj.clips) {
        mixv(c.id); mixv(c.mediaId); mixv(c.track); mixv(c.start); mixv(c.in); mixv(c.out);
        mixv(c.speed); mixv(c.keepPitch); mixv(c.xfade); mixv(c.streams); mixv(c.hold); mixv(c.reverse);
        const ClipFx& f = c.fx;
        float fx[10] = {f.opacity, f.volume, f.scale, f.posX, f.posY, f.brightness, f.contrast, f.saturation, f.fadeIn, f.fadeOut};
        mixb(fx, sizeof(fx));
        mixb(f.effect.data(), f.effect.size()); mixv(f.effectAmount);
    }
    return h;
}

void Editor::setStatus(const std::string& s, bool error) {
    status = s;
    statusError = error;
    statusTime = nowSec();
    logf("status: %s", s.c_str());
}

// ---------------------------------------------------------------- actions

void Editor::pushUndo() { pushUndo(proj); }

void Editor::pushUndo(const Project& before) {
    undoStack.push_back(before);
    if (undoStack.size() > 200) undoStack.erase(undoStack.begin());
    redoStack.clear();
}

void Editor::undo() {
    if (undoStack.empty()) return;
    redoStack.push_back(proj);
    proj = undoStack.back();
    undoStack.pop_back();
    if (!proj.find(selClip)) selClip = 0;
    setStatus("Desfeito");
}

void Editor::redo() {
    if (redoStack.empty()) return;
    undoStack.push_back(proj);
    proj = redoStack.back();
    redoStack.pop_back();
    if (!proj.find(selClip)) selClip = 0;
    setStatus("Refeito");
}

void Editor::importFiles(const std::vector<std::wstring>& files) {
    int ok = 0;
    std::string lastErr;
    for (auto& f : files) {
        if (!plat::exists(f) || plat::isDir(f)) continue;
        if (lowerExt(f) == "corte") { openFrom(f); return; }
        bool dup = false;
        for (auto& m : store.items) if (_wcsicmp(m->path.c_str(), f.c_str()) == 0) dup = true;
        if (dup) continue;
        std::string err;
        Media* m = store.import(f, err);
        if (!m) { lastErr = fileNameOf(f) + ": " + err; continue; }
        ok++;
        selMedia = m->id;
        // First video defines the project format, like most editors do.
        if (!proj.formatLocked && proj.clips.empty() && m->kind == MediaKind::Video && m->width > 0) {
            proj.width = m->width & ~1;
            proj.height = m->height & ~1;
            proj.fps = std::round(m->fps * 1000) / 1000;
            proj.formatLocked = true;
            setStatus("Projeto ajustado para " + std::to_string(proj.width) + "x" + std::to_string(proj.height) + " @ " +
                      std::to_string((int)std::lround(proj.fps)) + " fps");
        }
    }
    if (!lastErr.empty()) setStatus("Não importou " + lastErr, true);
    else if (ok) setStatus(ok == 1 ? "1 arquivo importado" : std::to_string(ok) + " arquivos importados");
}

int Editor::addToTimeline(int mediaId, int track, double start) {
    Media* m = store.get(mediaId);
    if (!m) return 0;
    pushUndo();
    int id = edit::addClip(proj, *m, track, start);
    selClip = id;
    return id;
}

void Editor::togglePlay() {
    if (playing) { setPlaying(false); return; }
    playRate = 1;
    setPlaying(true);
}

void Editor::shuttle(int dir) {
    double r = dir > 0 ? 1.0 : -1.0;
    if (playing && (playRate > 0) == (dir > 0)) r = clampv(playRate * 2, -8.0, 8.0);
    if (playing) setPlaying(false);
    playRate = r;
    setPlaying(true);
}

void Editor::toggleMarker() {
    double t = proj.snapFrame(playhead);
    pushUndo();
    for (size_t i = 0; i < proj.markers.size(); i++)
        if (std::fabs(proj.markers[i] - t) < 0.5 / proj.fps) {
            proj.markers.erase(proj.markers.begin() + i);
            setStatus("Marcador removido");
            return;
        }
    proj.markers.insert(std::upper_bound(proj.markers.begin(), proj.markers.end(), t), t);
    setStatus("Marcador em " + timecode(t, proj.fps));
}

void Editor::setPlaying(bool on) {
    if (on == playing) return;
    if (on) {
        double end = proj.duration();
        if (end <= 0) return;
        if (playRate > 0 && playhead >= end - 0.5 / proj.fps) playhead = 0;
        if (playRate < 0 && playhead <= 0.5 / proj.fps) playhead = end;
        playing = true;
        playStartPos = playhead;
        playStartWall = nowSec();
        audioPos = playhead;
        if (audio.ok() && playRate == 1) {
            audio.start();
            for (int i = 0; i < 3; i++) {
                eng.mix(proj, audioPos, AudioOut::kChunk, mixBuf.data());
                audio.submit(mixBuf.data());
                audioPos += (double)AudioOut::kChunk / kRate;
            }
        }
    } else {
        playing = false;
        audio.stop();
        playhead = clampv(proj.snapFrame(playhead), 0.0, std::max(0.0, proj.duration()));
    }
}

void Editor::seek(double t) {
    bool was = playing;
    if (was) setPlaying(false);
    playhead = std::max(0.0, proj.snapFrame(t));
    if (was) setPlaying(true);
}

void Editor::splitAtPlayhead() {
    Project before = proj;
    int n = 0;
    const Clip* sel = proj.find(selClip);
    if (sel && playhead > sel->start && playhead < sel->end()) {
        if (edit::split(proj, selClip, playhead)) n++;
    } else {
        std::vector<int> ids;
        for (auto& c : proj.clips) if (playhead > c.start && playhead < c.end()) ids.push_back(c.id);
        for (int id : ids) if (edit::split(proj, id, playhead)) n++;
    }
    if (n) { pushUndo(before); setStatus(n == 1 ? "Clipe dividido" : std::to_string(n) + " clipes divididos"); }
}

void Editor::deleteSelected(bool ripple) {
    if (!proj.find(selClip)) return;
    pushUndo();
    edit::remove(proj, selClip, ripple);
    selClip = 0;
}

void Editor::setClipSpeed(int clipId, double speed) {
    Clip* c = proj.find(clipId);
    if (!c || std::fabs(c->speed - speed) < 1e-9) return;
    pushUndo();
    edit::setSpeed(proj, clipId, speed);
    char b[64];
    snprintf(b, sizeof(b), "Velocidade %gx", proj.find(clipId) ? proj.find(clipId)->speed : speed);
    setStatus(b);
}

void Editor::unlinkAudio(int clipId) {
    Project before = proj;
    int id = edit::unlinkAudio(proj, clipId);
    if (!id) { setStatus("Não deu pra separar: sem trilha livre", true); return; }
    pushUndo(before);
    const Clip* a = proj.find(id);
    setStatus("Áudio separado na trilha T" + std::to_string(a ? a->track + 1 : 0));
}

void Editor::setTransition(int clipId, float seconds) {
    Clip* c = proj.find(clipId);
    if (!c) return;
    pushUndo();
    c->xfade = std::max(0.f, seconds);
    setStatus(seconds > 0 ? "Transição adicionada" : "Transição removida");
}

void Editor::freezeAtPlayhead(int clipId) {
    const Clip* c = proj.find(clipId);
    Media* m = c ? store.get(c->mediaId) : nullptr;
    if (!c || !(c->streams & kVideo) || !m || !m->hasVideo || playhead < c->start || playhead >= c->end()) {
        c = nullptr;   // the top visible video clip under the playhead
        for (int t = proj.tracks - 1; t >= 0 && !c; t--) {
            const Clip* x = proj.clipAt(t, playhead);
            Media* xm = x ? store.get(x->mediaId) : nullptr;
            if (x && !proj.hidden[t] && (x->streams & kVideo) && xm && xm->hasVideo) c = x;
        }
    }
    if (!c) { setStatus("Nenhum vídeo no playhead pra congelar", true); return; }
    Project before = proj;
    int id = edit::freezeFrame(proj, c->id, playhead, 2.0);
    if (!id) return;
    pushUndo(before);
    selClip = id;
    setStatus("Frame congelado por 2 s (puxe a borda pra mudar)");
}

void Editor::toggleReverse(int clipId) {
    Clip* c = proj.find(clipId);
    if (!c || c->hold > 0) return;
    pushUndo();
    c->reverse = !c->reverse;
    setStatus(c->reverse ? "Clipe invertido (toca ao contrário)" : "Clipe normal de novo");
}

bool Editor::saveTo(const std::wstring& path) {
    std::string err;
    if (!saveProject(proj, store, path, err)) { setStatus("Erro ao salvar: " + err, true); return false; }
    projectPath = path;
    savedHash = hashProject();
    setStatus("Projeto salvo: " + fileNameOf(path));
    return true;
}

bool Editor::openFrom(const std::wstring& path) {
    setPlaying(false);
    std::string err;
    Project p;
    if (!loadProject(p, store, path, err) && p.clips.empty()) { setStatus("Erro ao abrir: " + err, true); return false; }
    eng.reset();
    proj = p;
    undoStack.clear(); redoStack.clear();
    selClip = 0; playhead = 0;
    projectPath = path;
    savedHash = hashProject();
    fitZoom();
    if (!err.empty()) setStatus(err, true);
    else setStatus("Projeto aberto: " + fileNameOf(path));
    return true;
}

void Editor::newProject() {
    setPlaying(false);
    if (!confirmClose()) return;
    eng.reset();
    proj = Project{};
    undoStack.clear(); redoStack.clear();
    selClip = 0; playhead = 0; scrollX = 0; pps = 60;
    projectPath.clear();
    savedHash = hashProject();
    setStatus("Novo projeto");
}

void Editor::startExport(const std::wstring& path) {
    setPlaying(false);
    est.pause();
    proxies.pause();
    std::string err;
    if (!exporter.begin(*gpu, eng, proj, path, err)) { setStatus("Export falhou: " + err, true); return; }
}

void Editor::renderPreview(bool force) {
    double ft = std::floor(playhead * proj.fps + 1e-6) / proj.fps;
    uint64_t h = hashProject();
    if (!force && !previewPending && ft == renderedT && h == renderedHash && eng.comp.valid()) return;
    // Paused (scrubbing, stepping, editing): seeks run on a worker thread and the preview shows the nearest
    // frame reached until the exact one lands, so the playhead stays glued to the mouse even when a seek
    // has to decode a long GOP. Playback decodes in step, synchronously.
    // J/L at 2x+ or backwards: decoding every frame in order would fall behind, so show what is ready
    // (seeks run in the background) like scrubbing does
    bool exact = eng.render(proj, ft, !playing || playRate != 1, proxyMode != 0);
    previewPending = !exact;
    renderedT = ft;
    renderedHash = h;
}

// ---------------------------------------------------------------- dialogs

void Editor::importDialog() {
    if (!hwnd) return;
    setPlaying(false);
    std::vector<plat::Filter> f = {
        {L"Mídia", L"*.mp4;*.mov;*.m4v;*.mkv;*.avi;*.wmv;*.webm;*.mp3;*.wav;*.m4a;*.aac;*.flac;*.wma;*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff;*.webp"},
        {L"Todos os arquivos", L"*.*"}};
    std::vector<std::wstring> files;
    if (plat::fileDialog(hwnd, false, true, f, nullptr, nullptr, files)) importFiles(files);
}

void Editor::openDialog() {
    if (!hwnd) return;
    setPlaying(false);
    if (!confirmClose()) return;
    std::vector<plat::Filter> f = {{L"Projeto do Corte", L"*.corte"}};
    std::vector<std::wstring> files;
    if (plat::fileDialog(hwnd, false, false, f, nullptr, nullptr, files)) openFrom(files[0]);
}

bool Editor::saveDialog(bool saveAs) {
    if (!saveAs && !projectPath.empty()) return saveTo(projectPath);
    if (!hwnd) return false;
    setPlaying(false);
    std::vector<plat::Filter> f = {{L"Projeto do Corte", L"*.corte"}};
    std::vector<std::wstring> files;
    if (!plat::fileDialog(hwnd, true, false, f, L"corte", L"meu projeto.corte", files)) return false;
    return saveTo(files[0]);
}

void Editor::exportDialog() {
    if (!hwnd) return;
    if (proj.clips.empty()) { setStatus("Nada pra exportar: a timeline está vazia", true); return; }
    setPlaying(false);
    std::vector<plat::Filter> f = {{L"Vídeo MP4 (H.264)", L"*.mp4"}};
    std::wstring def = projectPath.empty() ? L"corte.mp4" : widen(fileNameOf(projectPath));
    if (def.size() > 6 && def.substr(def.size() - 6) == L".corte") def = def.substr(0, def.size() - 6) + L".mp4";
    std::vector<std::wstring> files;
    if (plat::fileDialog(hwnd, true, false, f, L"mp4", def.c_str(), files)) startExport(files[0]);
}

void Editor::exportFrameDialog() {
    if (!hwnd) return;
    if (proj.clips.empty()) { setStatus("Nada pra exportar: a timeline está vazia", true); return; }
    setPlaying(false);
    double t = playhead;
    std::vector<plat::Filter> f = {{L"Imagem PNG (sem perda)", L"*.png"}, {L"Imagem JPG", L"*.jpg;*.jpeg"}};
    std::wstring base = projectPath.empty() ? L"corte" : widen(fileNameOf(projectPath));
    if (base.size() > 6 && base.substr(base.size() - 6) == L".corte") base = base.substr(0, base.size() - 6);
    std::wstring tc = widen(timecode(t, proj.fps));
    for (auto& ch : tc) if (ch == L':') ch = L'-';
    std::wstring def = base + L" - frame " + tc + L".png";
    std::vector<std::wstring> files;
    if (plat::fileDialog(hwnd, true, false, f, L"png", def.c_str(), files)) exportFrame(t, files[0]);
}

bool Editor::exportFrame(double t, const std::wstring& path) {
    setPlaying(false);
    // synchronous render: the exact frame, not the approximate one a scrub may still be showing
    eng.render(proj, t, false);
    bool ok = gpu->saveImage(eng.comp, path);
    renderedT = -1;   // preview re-renders next frame
    if (ok) setStatus("Frame " + timecode(t, proj.fps) + " salvo: " + fileNameOf(path));
    else setStatus("Não deu pra salvar o frame em " + fileNameOf(path), true);
    return ok;
}

// ---------------------------------------------------------------- layout & helpers

void Editor::layout() {
    rTop = {0, 0, W, 44};
    float tlH = clampv(H * 0.40f, 230.f, 440.f);
    rTimeline = {0, H - tlH, W, tlH};
    float midY = rTop.b(), midH = rTimeline.y - midY;
    float binW = clampv(W * 0.18f, 220.f, 320.f), insW = clampv(W * 0.2f, 260.f, 340.f);
    rBin = {0, midY, binW, midH};
    rInspector = {W - insW, midY, insW, midH};
    rPreview = {binW, midY, W - binW - insW, midH};
    tlToolbar = {rTimeline.x, rTimeline.y, rTimeline.w, 34};
    tlRuler = {rTimeline.x, tlToolbar.b(), rTimeline.w, 24};
    tlTracks = {rTimeline.x, tlRuler.b(), rTimeline.w, rTimeline.b() - tlRuler.b() - 6};
    tlX0 = 96;
    tlX1 = rTimeline.r() - 8;
    trackH = clampv(tlTracks.h / proj.tracks, 30.f, 72.f);
}

Rect Editor::trackRect(int track) const {
    return {tlTracks.x, tlTracks.y + (proj.tracks - 1 - track) * trackH, tlTracks.w, trackH};
}

int Editor::trackAtY(float y) const {
    int row = (int)std::floor((y - tlTracks.y) / trackH);
    return clampv(proj.tracks - 1 - row, 0, proj.tracks - 1);
}

Rect Editor::clipRect(const Clip& c) const {
    Rect tr = trackRect(c.track);
    return {tToX(c.start), tr.y + 2, (float)(c.length() * pps), tr.h - 4};
}

double Editor::snapTime(double t, int excludeClip, double* dist) const {
    double best = t, bd = 1e9;
    if (snapOn) {
        double thr = 8.0 / pps;
        bd = thr;
        auto test = [&](double c) { double d = std::fabs(c - t); if (d < bd) { bd = d; best = c; } };
        test(0);
        test(playhead);
        for (double mk : proj.markers) test(mk);
        for (auto& c : proj.clips) {
            if (c.id == excludeClip) continue;
            test(c.start);
            test(c.end());
        }
    }
    if (dist) *dist = best == t ? 1e9 : bd;
    return best;
}

// Playhead magnet while scrubbing: within a few pixels of an edit point (a clip's start or end on any track,
// the start or end of the timeline) the playhead sticks to it; keep dragging and it lets go. Follows the
// Encaixe toggle (N); holding Alt scrubs freely.
double Editor::snapPlayhead(double t, bool noSnap, bool* snapped) const {
    double free = std::max(0.0, proj.snapFrame(t));
    *snapped = false;
    if (!snapOn || noSnap) return free;
    double best = free, bd = 8.0 / pps;
    auto test = [&](double c) {
        double d = std::fabs(c - t);
        if (d < bd) { bd = d; best = c; *snapped = true; }
    };
    test(0);
    test(proj.duration());
    for (double mk : proj.markers) test(mk);
    for (auto& c : proj.clips) {
        test(c.start);
        test(c.end());
    }
    return best;
}

void Editor::clampScroll() {
    float visible = tlX1 - tlX0;
    float maxS = std::max(0.f, (float)((proj.duration() + 30) * pps) - visible * 0.5f);
    scrollX = clampv(scrollX, 0.f, maxS);
}

void Editor::zoomAt(float factor, float mx) {
    double t = xToT(mx);
    pps = clampv(pps * factor, 1.f, 3000.f);
    scrollX = (float)(t * pps) - (mx - tlX0);
    clampScroll();
}

void Editor::fitZoom() {
    double d = std::max(5.0, proj.duration());
    float visible = std::max(100.f, tlX1 - tlX0 - 30);
    if (visible <= 100 && W > 0) visible = W - 140;
    pps = clampv((float)(visible / d), 1.f, 3000.f);
    scrollX = 0;
}

// ---------------------------------------------------------------- frame

void Editor::frame(Input& in, RenderTarget* target, int pw, int ph, float scale) {
    W = pw / scale;
    H = ph / scale;
    ui.begin(*gpu, in, (int)W, (int)H, scale);
    layout();

    if (!in.drops.empty()) importFiles(in.drops);
    // Right-click menu: Esc or a click outside closes it. A left click outside is swallowed (it only closes
    // the menu); a right click outside reaches the timeline, so it reopens right there.
    bool swallowClick = false;
    if (menuOpen) {
        for (size_t i = 0; i < in.keys.size(); i++)
            if (in.keys[i] == VK_ESCAPE) { menuOpen = false; in.keys.erase(in.keys.begin() + i); break; }
        if ((in.pressed[0] || in.pressed[1]) && !menuRect.hit(in.mx, in.my)) {
            menuOpen = false;
            swallowClick = in.pressed[0];
        }
        if (exporter.active || playing) menuOpen = false;
    }
    if (!exporter.active) handleKeys(in);
    updatePlayback();

    if (exporter.active) {
        exporter.step(0.030);
        if (!exporter.active) {
            if (exporter.done) {
                lastExport = exporter.path;
                char buf[160];
                snprintf(buf, sizeof(buf), "Exportado em %.1f s (%.0f fps): ", exporter.elapsed,
                         exporter.total / std::max(1e-6, exporter.elapsed));
                setStatus(buf + fileNameOf(exporter.path));
            } else if (exporter.failed) {
                setStatus("Export falhou: " + exporter.error, true);
            }
            renderedT = -1;
        }
    }
    if (playing) eng.prefetch(proj, playhead, 1.5, proxyMode != 0);
    if (!exporter.active) renderPreview();
    // Size estimate: only while idle, a few ms per frame so the UI stays at full rate.
    if (exporter.active || playing) est.pause();
    else if (drag == Drag::None) est.update(proj, hashProject(), 0.004);
    if (!exporter.active) {
        eng.warmAudio(proj);   // time-stretched audio of clips with speed != 1, in the background
        std::vector<int> ids;
        for (auto& c : proj.clips)
            if ((c.streams & kVideo) && std::find(ids.begin(), ids.end(), c.mediaId) == ids.end()) ids.push_back(c.mediaId);
        strips.update(ids, 0.002);
        proxies.update(proxyMode, 0.003);
        if (!proxies.finished.empty()) { setStatus("Proxy pronto: " + proxies.finished); proxies.finished.clear(); }
    }
    if (speedPending && !in.down[0]) {   // speed slider released: now clear what the clip grew over
        if (Clip* c = proj.find(speedPending)) edit::setSpeed(proj, c->id, c->speed);
        speedPending = 0;
    }
    if (nowSec() - lastCollect > 2) { eng.collect(proj); lastCollect = nowSec(); }
    autosaveTick();
    if (!exporter.active && nowSec() - lastEffectScan > 1) {   // edit a .hlsl and see it in a second
        lastEffectScan = nowSec();
        if (gpu->reloadEffects()) renderedT = -1;
    }

    // While exporting the overlay is modal: panels see the mouse as far away. Same under an open menu.
    bool modal = exporter.active;
    float smx = in.mx, smy = in.my;
    if (modal || menuOpen || swallowClick) in.mx = in.my = -1e6f;
    ui.rect({0, 0, W, H}, theme::bg);
    drawPreview();
    drawBin();
    drawInspector();
    drawTimeline();
    drawTopBar();
    drawStatus();
    in.mx = smx; in.my = smy;
    if (menuOpen && !modal) drawContextMenu();
    if (modal) drawExportOverlay();
    ui.end();

    gpu->drawUI(target, pw, ph, scale, ui.v, ui.cmds, theme::bg.r, theme::bg.g, theme::bg.b);
}

void Editor::handleKeys(Input& in) {
    for (int k : in.keys) {
        bool ctrl = in.ctrl, shift = in.shift;
        double frameT = 1.0 / proj.fps;
        if (ctrl) {
            if (k == 'Z' && !shift) undo();
            else if (k == 'Y' || (k == 'Z' && shift)) redo();
            else if (k == 'S') saveDialog(shift);
            else if (k == 'O') openDialog();
            else if (k == 'I') importDialog();
            else if (k == 'E') exportDialog();
            else if (k == 'N') newProject();
            continue;
        }
        switch (k) {
        case VK_SPACE: togglePlay(); break;
        case 'L': shuttle(1); break;
        case 'J': shuttle(-1); break;
        case 'K': setPlaying(false); break;
        case 'M': toggleMarker(); break;
        case 'S': splitAtPlayhead(); break;
        case VK_DELETE: case VK_BACK: deleteSelected(shift); break;
        case VK_LEFT: seek(playhead - (shift ? 1.0 : frameT)); break;
        case VK_RIGHT: seek(playhead + (shift ? 1.0 : frameT)); break;
        case VK_HOME: seek(0); scrollX = 0; break;
        case VK_END: seek(proj.duration()); break;
        case VK_UP: case VK_DOWN: {
            // jump to previous / next edit point
            double best = k == VK_UP ? -1 : 1e18;
            std::vector<double> pts = proj.markers;
            for (auto& c : proj.clips) { pts.push_back(c.start); pts.push_back(c.end()); }
            for (double e : pts) {
                if (k == VK_UP && e < playhead - 1e-6 && e > best) best = e;
                if (k == VK_DOWN && e > playhead + 1e-6 && e < best) best = e;
            }
            if (best >= 0 && best < 1e17) seek(best);
            break;
        }
        case VK_OEM_PLUS: case VK_ADD: zoomAt(1.4f, tToX(playhead)); break;
        case VK_OEM_MINUS: case VK_SUBTRACT: zoomAt(1 / 1.4f, tToX(playhead)); break;
        case 'N': snapOn = !snapOn; setStatus(snapOn ? "Encaixe ligado" : "Encaixe desligado"); break;
        case 'F': fitZoom(); break;
        case VK_ESCAPE: selClip = 0; break;
        }
    }
}

void Editor::updatePlayback() {
    if (!playing) return;
    playhead = playStartPos + (nowSec() - playStartWall) * playRate;
    double end = proj.duration();
    if (playhead >= end || playhead <= 0) {
        playhead = clampv(playhead, 0.0, end);
        setPlaying(false);
        return;
    }
    if (audio.ok() && playRate == 1) {
        int guard = 0;
        while (audio.queued() < 4 && guard++ < 8) {
            eng.mix(proj, audioPos, AudioOut::kChunk, mixBuf.data());
            audio.submit(mixBuf.data());
            audioPos += (double)AudioOut::kChunk / kRate;
        }
    }
    // keep the playhead in view
    float x = tToX(playhead);
    if (x > tlX1 - 30 || x < tlX0) { scrollX += x - (tlX0 + (tlX1 - tlX0) * 0.15f); clampScroll(); }
}

// ---------------------------------------------------------------- panels

void Editor::drawTopBar() {
    ui.rect(rTop, theme::panel);
    ui.rect({0, rTop.b() - 1, W, 1}, theme::line);
    ui.text("CORTE", 16, (rTop.h - ui.lineH(true)) / 2, theme::accent, 0, true);
    float x = 16 + ui.textW("CORTE", true) + 22, y = 7, h = rTop.h - 14;
    auto btn = [&](const char* l, bool en = true) {
        float w = ui.textW(l) + 24;
        bool r = ui.button(l, {x, y, w, h}, en);
        x += w + 6;
        return r;
    };
    if (btn("Novo")) newProject();
    if (btn("Abrir")) openDialog();
    if (btn("Salvar")) saveDialog(false);
    x += 10;
    if (btn("Importar")) importDialog();
    x += 10;
    if (btn("Desfazer", !undoStack.empty())) undo();
    if (btn("Refazer", !redoStack.empty())) redo();
    float ew = 120;
    Rect er{W - ew - 12, y, ew, h};
    if (ui.button("Exportar", er, !proj.clips.empty(), true)) exportDialog();
    std::string name = projectPath.empty() ? "Sem título" : fileNameOf(projectPath);
    if (hashProject() != savedHash) name += " *";
    ui.label(name.c_str(), {x + 20, 0, er.x - x - 40, rTop.h}, theme::dim, 2);
}

void Editor::drawBin() {
    ui.rect(rBin, theme::panel);
    ui.rect({rBin.r() - 1, rBin.y, 1, rBin.h}, theme::line);
    ui.text("Mídia", rBin.x + 12, rBin.y + 8, theme::text, 0, true);
    if (ui.button("+ Importar", {rBin.r() - 104, rBin.y + 8, 92, 26})) importDialog();
    Rect list{rBin.x, rBin.y + 42, rBin.w - 1, rBin.h - 42};
    const float rowH = 62;
    float contentH = store.items.size() * rowH;
    if (ui.hovered(list) && ui.in->wheel != 0 && drag == Drag::None) binScroll -= ui.in->wheel * 60;
    binScroll = clampv(binScroll, 0.f, std::max(0.f, contentH - list.h));
    ui.pushClip(list);
    if (store.items.empty()) {
        ui.label("Arraste vídeos, áudios ou", {list.x + 12, list.y + 20, list.w - 24, 20}, theme::dim, 1);
        ui.label("imagens pra cá, ou clique", {list.x + 12, list.y + 40, list.w - 24, 20}, theme::dim, 1);
        ui.label("em Importar (Ctrl+I)", {list.x + 12, list.y + 60, list.w - 24, 20}, theme::dim, 1);
    }
    float y = list.y - binScroll;
    for (auto& mp : store.items) {
        Media& m = *mp;
        Rect row{list.x + 6, y + 3, list.w - 12, rowH - 6};
        bool over = ui.hovered(row) && ui.hovered(list);
        bool used = false;
        for (auto& c : proj.clips) if (c.mediaId == m.id) used = true;
        ui.rect(row, m.id == selMedia ? theme::btnHot : (over ? theme::panel2 : theme::panel));
        Rect th{row.x + 4, row.y + 4, 85, row.h - 8};
        ui.rect(th, rgb(0x000000));
        if (m.thumb) ui.image(raw(m.thumb), th);
        else {
            ui.rect(th.pad(1), theme::clipAudio);
            ui.label("ÁUDIO", th, rgb(0xffffff, 0.9f), 1);
        }
        float tx = th.r() + 8;
        ui.label(m.name.c_str(), {tx, row.y + 4, row.r() - tx - 4, 20}, theme::text);
        std::string info;
        if (m.kind == MediaKind::Image) info = std::to_string(m.width) + "x" + std::to_string(m.height) + " · imagem";
        else if (m.kind == MediaKind::Audio) info = "áudio · " + shortDuration(m.duration);
        else {
            char b[64];
            snprintf(b, sizeof(b), "%dx%d · %.0f fps · %s", m.width, m.height, m.fps, shortDuration(m.duration).c_str());
            info = b;
        }
        ui.label(info.c_str(), {tx, row.y + 22, row.r() - tx - 4, 18}, theme::dim);
        std::string st = m.audioState.load() == 0 ? "lendo áudio..." : (used ? "na timeline" : "");
        if (m.proxyState == 1) {
            char pb[48];
            snprintf(pb, sizeof(pb), "%sproxy %.0f%%", st.empty() ? "" : " · ", m.proxyProgress * 100);
            st += pb;
        } else if (m.proxyState == 2 && proxyMode) st += st.empty() ? "proxy pronto" : " · proxy";
        if (!st.empty()) ui.label(st.c_str(), {tx, row.y + 38, row.r() - tx - 4, 16}, used ? theme::accent2 : theme::dim);
        if (over && ui.in->pressed[0] && drag == Drag::None) {
            selMedia = m.id;
            if (ui.in->dbl) {
                double at = edit::trackEnd(proj, 0);
                addToTimeline(m.id, 0, at);
                setStatus("Adicionado no fim da T1");
            } else {
                drag = Drag::BinPending;
                dragMedia = m.id;
                pressX = ui.in->mx; pressY = ui.in->my;
            }
        }
        y += rowH;
    }
    ui.popClip();
    if (drag == Drag::BinPending) {
        if (!ui.in->down[0]) drag = Drag::None;
        else if (std::fabs(ui.in->mx - pressX) + std::fabs(ui.in->my - pressY) > 5) drag = Drag::Bin;
    }
}

void Editor::drawPreview() {
    ui.rect(rPreview, rgb(0x101114));
    Rect bar{rPreview.x, rPreview.b() - 46, rPreview.w, 46};
    Rect area{rPreview.x + 12, rPreview.y + 12, rPreview.w - 24, bar.y - rPreview.y - 18};
    float ar = (float)proj.width / proj.height;
    float w = area.w, h = w / ar;
    if (h > area.h) { h = area.h; w = h * ar; }
    Rect img{area.x + (area.w - w) / 2, area.y + (area.h - h) / 2, w, h};
    ui.rect(img, rgb(0x000000));
    if (eng.comp.valid() && !proj.clips.empty()) ui.image(raw(eng.comp.view), img);
    if (proj.clips.empty()) {
        ui.label("Importe um vídeo e arraste pra timeline", img, theme::dim, 1);
    }
    ui.frame(img, theme::line);

    // transport
    ui.rect(bar, theme::panel);
    ui.rect({bar.x, bar.y, bar.w, 1}, theme::line);
    float cx = bar.x + bar.w / 2, by = bar.y + 8, bh = 30;
    Rect bPlay{cx - 22, by, 44, bh};
    Rect bPrev{cx - 22 - 6 - 36, by, 36, bh}, bStart{bPrev.x - 6 - 36, by, 36, bh};
    Rect bNext{cx + 22 + 6, by, 36, bh}, bEnd{bNext.r() + 6, by, 36, bh};
    if (ui.button("|<", bStart)) seek(0);
    if (ui.button("<", bPrev)) seek(playhead - 1.0 / proj.fps);
    if (ui.button(" ", bPlay, true, playing, (void*)1)) togglePlay();
    if (playing && playRate != 1) {   // J/L shuttle speed next to the play button
        char rb[32];
        snprintf(rb, sizeof(rb), "%s %gx", playRate < 0 ? "<<" : ">>", std::fabs(playRate));
        ui.text(rb, bPlay.x - 160, by + (bh - ui.lineH()) / 2, theme::accent2);
    }
    if (playing) {
        ui.rect({bPlay.x + 15, by + 8, 5, bh - 16}, rgb(0x101010));
        ui.rect({bPlay.x + 24, by + 8, 5, bh - 16}, rgb(0x101010));
    } else {
        ui.tri(bPlay.x + 16, by + 7, bPlay.x + 16, by + bh - 7, bPlay.x + 30, by + bh / 2, theme::text);
    }
    if (ui.button(">", bNext)) seek(playhead + 1.0 / proj.fps);
    if (ui.button(">|", bEnd)) seek(proj.duration());
    std::string tc = timecode(playhead, proj.fps);
    ui.text(tc.c_str(), bar.x + 14, bar.y + (bar.h - ui.lineH(true)) / 2, theme::text, 0, true);
    std::string tot = "/ " + timecode(proj.duration(), proj.fps);
    ui.text(tot.c_str(), bar.x + 22 + ui.textW(tc.c_str(), true), bar.y + (bar.h - ui.lineH()) / 2 + 1, theme::dim);
    char fmt[64];
    snprintf(fmt, sizeof(fmt), "%dx%d · %g fps", proj.width, proj.height, proj.fps);
    ui.text(fmt, bar.r() - 14, bar.y + (bar.h - ui.lineH()) / 2, theme::dim, 2);
}

void Editor::drawInspector() {
    Rect r = rInspector;
    ui.rect(r, theme::panel);
    ui.rect({r.x, r.y, 1, r.h}, theme::line);
    // scrolls with the wheel when the content is taller than the panel
    Input& in = *ui.in;
    if (selClip != inspClip) { inspClip = selClip; inspScroll = 0; }
    if (ui.hovered(r) && in.wheel != 0 && drag == Drag::None) inspScroll -= in.wheel * 60;
    inspScroll = std::max(0.f, inspScroll);
    float smx = in.mx, smy = in.my;
    if (!ui.hovered(r) && !in.down[0]) in.mx = in.my = -1e6f;   // scrolled-out widgets must not catch clicks
    ui.pushClip(r);
    float x = r.x + 14, w = r.w - 28, y = r.y + 8 - inspScroll;
    auto finish = [&]() {
        float contentH = y + inspScroll - r.y + 12;
        inspScroll = std::min(inspScroll, std::max(0.f, contentH - r.h));
        if (contentH > r.h) {   // scroll bar
            float bh = r.h * r.h / contentH, by = r.y + (r.h - bh) * inspScroll / std::max(1.f, contentH - r.h);
            ui.rect({r.r() - 4, by, 3, bh}, theme::line);
        }
        ui.popClip();
        in.mx = smx; in.my = smy;
    };
    Clip* c = proj.find(selClip);
    Project before;
    bool pressedNow = ui.in->pressed[0];
    if (pressedNow) before = proj;
    bool started = false;

    if (c) {
        Media* m = store.get(c->mediaId);
        ui.text("Clipe", x, y, theme::text, 0, true);
        y += 30;
        ui.label(m ? m->name.c_str() : "?", {x, y, w, 18}, theme::accent2);
        y += 20;
        char info[128];
        snprintf(info, sizeof(info), "T%d · início %s · duração %s", c->track + 1, timecode(c->start, proj.fps).c_str(),
                 shortDuration(c->length()).c_str());
        ui.label(info, {x, y, w, 18}, theme::dim);
        y += 26;
        ClipFx& f = c->fx;
        const float sh = 26;
        bool vis = m && m->hasVideo && (c->streams & kVideo), aud = m && m->hasAudio && (c->streams & kAudio);
        float maxFade = (float)std::max(0.0, c->length() / 2);
        // speed (not for still images: their length is just their length)
        if (c->hold > 0) {
            ui.label("Frame congelado (puxe a borda direita pra mudar a duração)", {x, y, w, 18}, theme::dim);
            y += 26;
        } else if (m && m->kind != MediaKind::Image) {
            ui.label("Velocidade", {x, y, w, 18}, theme::dim);
            y += 20;
            static const double presets[] = {0.25, 0.5, 1, 2, 4};
            float pw = (w - 16) / 5;
            for (int i = 0; i < 5; i++) {
                char l[16];
                snprintf(l, sizeof(l), "%gx", presets[i]);
                bool on = std::fabs(c->speed - presets[i]) < 1e-6;
                if (ui.button(l, {x + i * (pw + 4), y, pw, 26}, true, on, (void*)(intptr_t)(200 + i))) {
                    setClipSpeed(c->id, presets[i]);
                    finish();
                    return;
                }
            }
            y += 30;
            float sp = (float)c->speed;
            if (ui.slider("Ajuste fino", {x, y, w, sh}, sp, (float)edit::kMinSpeed, (float)edit::kMaxSpeed, "%.2fx", 1, &started)) {
                c->speed = clampv((double)sp, edit::kMinSpeed, edit::kMaxSpeed);
                c->fx.fadeIn = std::min(c->fx.fadeIn, (float)(c->length() / 2));
                c->fx.fadeOut = std::min(c->fx.fadeOut, (float)(c->length() / 2));
                speedPending = c->id;
            }
            y += sh;
            if (aud && c->speed != 1) {
                if (ui.button(c->keepPitch ? "Manter tom do áudio: sim" : "Manter tom do áudio: não", {x, y + 2, w, 26}, true,
                              c->keepPitch)) {
                    pushUndo();
                    c->keepPitch = !c->keepPitch;
                }
                y += 32;
            }
            y += 6;
        }
        // transition with the clip right before it on the track
        if (const Clip* prev = proj.prevAdjacent(*c)) {
            float maxX = (float)std::min({2.0, prev->length(), c->length()});
            ui.slider("Transição", {x, y, w, sh}, c->xfade, 0, maxX, "%.2fs", 0, &started);
            y += sh;
        } else {
            ui.label("Transição: encoste num clipe à esquerda", {x, y, w, sh}, theme::dim);
            y += sh;
        }
        y += 6;
        if (vis) {
            ui.slider("Opacidade", {x, y, w, sh}, f.opacity, 0, 1, "%.2f", 1, &started); y += sh;
            ui.slider("Escala", {x, y, w, sh}, f.scale, 0.1f, 4, "%.2fx", 1, &started); y += sh;
            ui.slider("Posição X", {x, y, w, sh}, f.posX, -1, 1, "%+.2f", 0, &started); y += sh;
            ui.slider("Posição Y", {x, y, w, sh}, f.posY, -1, 1, "%+.2f", 0, &started); y += sh + 6;
            ui.slider("Brilho", {x, y, w, sh}, f.brightness, -0.5f, 0.5f, "%+.2f", 0, &started); y += sh;
            ui.slider("Contraste", {x, y, w, sh}, f.contrast, 0, 2, "%.2f", 1, &started); y += sh;
            ui.slider("Saturação", {x, y, w, sh}, f.saturation, 0, 2, "%.2f", 1, &started); y += sh + 6;
        }
        if (aud) { ui.slider("Volume", {x, y, w, sh}, f.volume, 0, 2, "%.2f", 1, &started); y += sh + 6; }
        if (vis) {   // effects from the effects folder
            ui.label("Efeito (pasta effects)", {x, y, w, 18}, theme::dim);
            y += 20;
            int n = (int)gpu->effects.size() + 1;
            float ew = (w - 4) / 2;
            for (int i = 0; i < n; i++) {
                const char* nm = i == 0 ? "Nenhum" : gpu->effects[i - 1].name.c_str();
                bool on = i == 0 ? f.effect.empty() : f.effect == gpu->effects[i - 1].name;
                Rect bt{x + (i % 2) * (ew + 4), y + (i / 2) * 30, ew, 26};
                if (ui.button(nm, bt, true, on, (void*)(intptr_t)(400 + i)) && !on) {
                    pushUndo();
                    f.effect = i == 0 ? std::string() : gpu->effects[i - 1].name;
                }
            }
            y += ((n + 1) / 2) * 30;
            if (!f.effect.empty()) {
                const Effect* e = gpu->effect(f.effect);
                if (!e) { ui.label("(arquivo do efeito não encontrado)", {x, y, w, 18}, rgb(0xff6060)); y += 20; }
                else if (!e->error.empty()) {
                    std::string first = e->error.substr(0, e->error.find('\n'));
                    ui.label(("erro: " + first).c_str(), {x, y, w, 18}, rgb(0xff6060));
                    y += 20;
                }
                ui.slider("Intensidade", {x, y, w, sh}, f.effectAmount, 0, 1, "%.2f", 1, &started);
                y += sh;
            }
            y += 6;
        }
        ui.slider("Fade in", {x, y, w, sh}, f.fadeIn, 0, std::min(5.f, maxFade), "%.1fs", 0, &started); y += sh;
        ui.slider("Fade out", {x, y, w, sh}, f.fadeOut, 0, std::min(5.f, maxFade), "%.1fs", 0, &started); y += sh + 10;
        float bw = (w - 8) / 2;
        if (vis && c->hold <= 0 && m->kind != MediaKind::Image) {
            if (ui.button("Congelar frame", {x, y, bw, 28})) { freezeAtPlayhead(c->id); finish(); return; }
            if (ui.button(c->reverse ? "Invertido: sim" : "Inverter", {x + bw + 8, y, bw, 28}, true, c->reverse)) {
                toggleReverse(c->id);
                finish();
                return;
            }
            y += 36;
        }
        if (m && m->hasVideo && m->hasAudio && c->streams == (kVideo | kAudio) && c->hold <= 0) {
            if (ui.button("Separar áudio do vídeo", {x, y, w, 28})) { unlinkAudio(c->id); finish(); return; }
            y += 36;
        } else if (c->streams != (kVideo | kAudio)) {
            ui.label(c->streams == kAudio ? "Só o áudio (separado do vídeo)" : "Só o vídeo (áudio separado)", {x, y, w, 18},
                     theme::dim);
            y += 24;
        }
        if (ui.button("Resetar efeitos", {x, y, bw, 28})) { pushUndo(); c->fx = ClipFx{}; }
        if (ui.button("Excluir clipe", {x + bw + 8, y, bw, 28})) { deleteSelected(false); finish(); return; }
        y += 36;
        ui.label("Dica: duplo clique num slider volta ao padrão", {x, y, w, 18}, theme::dim);
        y += 18;
        if (started && pressedNow) pushUndo(before);
        finish();
        return;
    }

    ui.text("Projeto", x, y, theme::text, 0, true);
    y += 34;
    ui.label("Resolução", {x, y, w, 18}, theme::dim);
    y += 22;
    struct Res { int w, h; const char* n; };
    static const Res res[] = {{1920, 1080, "1080p"}, {2560, 1440, "1440p"}, {3840, 2160, "4K"},
                              {1280, 720, "720p"},   {1080, 1920, "Vertical"}, {1080, 1080, "Quadrado"}};
    float bw = (w - 8) / 3;
    for (int i = 0; i < 6; i++) {
        Rect b{x + (i % 3) * (bw + 4), y + (i / 3) * 32, bw, 28};
        bool on = proj.width == res[i].w && proj.height == res[i].h;
        if (ui.button(res[i].n, b, true, on)) {
            pushUndo();
            proj.width = res[i].w; proj.height = res[i].h; proj.formatLocked = true;
        }
    }
    y += 70;
    ui.label("Quadros por segundo", {x, y, w, 18}, theme::dim);
    y += 22;
    static const double fpss[] = {24, 30, 60, 120};
    float fw = (w - 12) / 4;
    for (int i = 0; i < 4; i++) {
        char l[16];
        snprintf(l, sizeof(l), "%g", fpss[i]);
        bool on = std::fabs(proj.fps - fpss[i]) < 0.01;
        if (ui.button(l, {x + i * (fw + 4), y, fw, 28}, true, on, (void*)(intptr_t)(100 + i))) {
            pushUndo();
            proj.fps = fpss[i]; proj.formatLocked = true;
        }
    }
    y += 40;
    char tl[64];
    snprintf(tl, sizeof(tl), "Trilhas: %d", proj.tracks);
    ui.label(tl, {x, y, w * 0.5f, 28}, theme::dim);
    bool topEmpty = true;
    for (auto& cc : proj.clips) if (cc.track == proj.tracks - 1) topEmpty = false;
    if (ui.button("-", {x + w - 70, y, 32, 28}, proj.tracks > 1 && topEmpty)) { pushUndo(); proj.tracks--; }
    if (ui.button("+", {x + w - 32, y, 32, 28}, proj.tracks < kMaxTracks)) { pushUndo(); proj.tracks++; }
    y += 40;
    ui.label("Proxy na prévia (vídeos pesados)", {x, y, w, 18}, theme::dim);
    y += 22;
    static const char* pm[] = {"Desligado", "> 1440p", "Todos"};
    float qw = (w - 8) / 3;
    for (int i = 0; i < 3; i++) {
        if (ui.button(pm[i], {x + i * (qw + 4), y, qw, 28}, true, proxyMode == i, (void*)(intptr_t)(300 + i)) && proxyMode != i) {
            proxyMode = i;
            renderedT = -1;
            if (FILE* cf = plat::open(plat::appDataDir() + plat::kSep + L"config.txt", "wb")) {
                fprintf(cf, "proxy=%d\n", proxyMode);
                fclose(cf);
            }
        }
    }
    y += 44;
    ui.rect({x, y, w, 1}, theme::line);
    y += 12;
    ui.label("Exportação", {x, y, w, 18}, theme::text);
    y += 22;
    ui.label("MP4 · H.264 qualidade constante · AAC", {x, y, w, 18}, theme::dim);
    y += 20;
    char sz[64];
    if (proj.duration() <= 0) snprintf(sz, sizeof sz, "Tamanho estimado: -");
    else if (est.mb < 0) snprintf(sz, sizeof sz, "Tamanho estimado: calculando...");
    else if (est.mb < 10) snprintf(sz, sizeof sz, "Tamanho estimado: ~%.1f MB", est.mb);
    else snprintf(sz, sizeof sz, "Tamanho estimado: ~%.0f MB", est.mb);
    ui.label(sz, {x, y, w, 18}, est.mb < 0 ? theme::dim : theme::text);
    y += 20;
    ui.label(("GPU: " + gpu->adapterName).c_str(), {x, y, w, 18}, theme::dim);
    y += 26;
    if (!lastExport.empty()) {
        ui.label(("Último: " + fileNameOf(lastExport)).c_str(), {x, y, w, 18}, theme::accent2);
        y += 22;
        if (ui.button("Mostrar na pasta", {x, y, w, 28})) {
            plat::reveal(lastExport);
        }
        y += 36;
    }
    y = std::max(y, r.b() - 138);
    ui.label("Espaço play · S dividir · Del excluir", {x, y, w, 18}, theme::dim); y += 18;
    ui.label("Shift+Del excluir e fechar buraco", {x, y, w, 18}, theme::dim); y += 18;
    ui.label("Setas: frame · Shift+setas: 1 s", {x, y, w, 18}, theme::dim); y += 18;
    ui.label("Cima/baixo: pular cortes · F ajustar", {x, y, w, 18}, theme::dim); y += 18;
    ui.label("J/K/L tocar trás/pausa/frente · M marcador", {x, y, w, 18}, theme::dim); y += 18;
    ui.label("Ctrl+roda zoom · N encaixe", {x, y, w, 18}, theme::dim);
    y += 18;
    finish();
}

void Editor::drawTimeline() {
    Input& in = *ui.in;
    Rect area = rTimeline;
    ui.rect(area, theme::panel);
    ui.rect({area.x, area.y, area.w, 1}, theme::line);

    // toolbar
    float x = 10, y = tlToolbar.y + 5, h = 24;
    auto btn = [&](const char* l, bool en = true, bool on = false) {
        float w = ui.textW(l) + 20;
        bool r = ui.button(l, {x, y, w, h}, en, on);
        x += w + 6;
        return r;
    };
    if (btn("Dividir (S)", !proj.clips.empty())) splitAtPlayhead();
    if (btn("Excluir", proj.find(selClip) != nullptr)) deleteSelected(false);
    if (btn("Encaixe", true, snapOn)) snapOn = !snapOn;
    x += 8;
    if (btn("-")) zoomAt(1 / 1.5f, tToX(playhead));
    if (btn("+")) zoomAt(1.5f, tToX(playhead));
    if (btn("Ajustar")) fitZoom();

    Rect timeArea{tlX0, tlRuler.y, tlX1 - tlX0, tlTracks.b() - tlRuler.y};
    bool overTime = ui.hovered(timeArea);
    bool overTL = ui.hovered({0, tlRuler.y, W, tlTracks.b() - tlRuler.y});
    if (overTL && in.wheel != 0) {
        if (in.ctrl) zoomAt(in.wheel > 0 ? 1.25f : 0.8f, std::max(in.mx, tlX0));
        else { scrollX -= in.wheel * 80; clampScroll(); }
    }

    // ruler
    ui.rect(tlRuler, theme::panel2);
    static const double steps[] = {0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 1800, 3600};
    double step = 3600;
    for (double s : steps) if (s * pps >= 80) { step = s; break; }
    ui.pushClip({tlX0, tlRuler.y, tlX1 - tlX0, tlTracks.b() - tlRuler.y});
    double t0 = std::max(0.0, xToT(tlX0)), t1 = xToT(tlX1);
    double frameT = 1.0 / proj.fps;
    if (frameT * pps >= 6) {
        for (double t = std::floor(t0 / frameT) * frameT; t <= t1; t += frameT)
            ui.rect({tToX(t), tlRuler.b() - 4, 1, 4}, theme::line);
    }
    double minor = step / 5;
    for (double t = std::floor(t0 / minor) * minor; t <= t1; t += minor)
        ui.rect({tToX(t), tlRuler.b() - 6, 1, 6}, theme::dim);
    for (double t = std::floor(t0 / step) * step; t <= t1; t += step) {
        float px = tToX(t);
        ui.rect({px, tlRuler.y + 4, 1, tlRuler.h - 4}, theme::dim);
        // "m:ss", or "m:ss.d" when zoomed in below one second per label
        char l[32];
        long long whole = (long long)std::floor(t + 1e-6);
        if (step < 1) snprintf(l, sizeof(l), "%lld:%02lld.%d", whole / 60, whole % 60, (int)std::lround((t - whole) * 10) % 10);
        else snprintf(l, sizeof(l), "%lld:%02lld", whole / 60, whole % 60);
        ui.text(l, px + 4, tlRuler.y + 3, theme::dim);
    }
    ui.popClip();

    // tracks
    for (int t = 0; t < proj.tracks; t++) {
        Rect tr = trackRect(t);
        ui.rect({tr.x, tr.y, tr.w, tr.h - 1}, (t % 2) ? rgb(0x1a1c21) : rgb(0x1e2026));
        ui.rect({tr.x, tr.b() - 1, tr.w, 1}, theme::line);
        Rect head{tr.x, tr.y, tlX0 - 6, tr.h - 1};
        ui.rect(head, theme::panel2);
        char nm[8];
        snprintf(nm, sizeof(nm), "T%d", t + 1);
        ui.text(nm, head.x + 10, head.y + (head.h - ui.lineH(true)) / 2, theme::text, 0, true);
        float bx = head.r() - 56, bsz = std::min(22.f, head.h - 8);
        Rect bv{bx, head.y + (head.h - bsz) / 2, 24, bsz}, ba{bx + 28, bv.y, 24, bsz};
        if (ui.button("V", bv, true, proj.hidden[t], &proj.hidden[t])) { pushUndo(); proj.hidden[t] = !proj.hidden[t]; }
        if (ui.button("A", ba, true, proj.muted[t], &proj.muted[t])) { pushUndo(); proj.muted[t] = !proj.muted[t]; }
    }
    ui.rect({tlX0 - 6, tlRuler.y, 6, tlTracks.b() - tlRuler.y}, theme::panel);

    // clips
    ui.pushClip({tlX0, tlTracks.y, tlX1 - tlX0, tlTracks.h});
    int hoverClip = 0, hoverZone = 0;   // zone: 1 left edge, 2 body, 3 right edge
    for (auto& c : proj.clips) {
        Rect cr = clipRect(c);
        if (cr.r() < tlX0 || cr.x > tlX1) continue;
        Media* m = store.get(c.mediaId);
        bool sel = c.id == selClip;
        bool dragging = (drag == Drag::Move || drag == Drag::TrimL || drag == Drag::TrimR) && dragClip == c.id;
        bool showVideo = m && m->hasVideo && (c.streams & kVideo);
        bool showAudio = m && m->hasAudio && (c.streams & kAudio) && m->audioState.load() == 1 && !m->peaks.empty();
        C4 col = !m ? rgb(0x555555) : (m->kind == MediaKind::Image ? theme::clipImage
                                     : (!showVideo ? theme::clipAudio : theme::clipVideo));
        if (proj.hidden[c.track] && showVideo) col.a = 0.45f;
        if (dragging) col.a = 0.85f;
        ui.rect(cr, col);
        C4 dark = {col.r * 0.6f, col.g * 0.6f, col.b * 0.6f, col.a};
        float cw = cr.w;
        Rect inner{cr.x + 1, cr.y + 1, cr.w - 2, cr.h - 2};
        ui.pushClip({std::max(cr.x, tlX0), cr.y, std::min(cr.r(), tlX1) - std::max(cr.x, tlX0), cr.h});
        // filmstrip on top, waveform below (or the whole body when the clip has only one of them)
        float bodyY = cr.y + 17, bodyH = cr.h - 17;
        float vidH = showVideo ? (showAudio ? bodyH * 0.58f : bodyH) : 0;
        if (showVideo && vidH > 12 && cr.h > 30) {
            float th = vidH - 2, tw = th * (m->width > 0 && m->height > 0 ? (float)m->width / m->height : 16.f / 9.f);
            float ty = bodyY + 1;
            if (m->kind == MediaKind::Image || m->strip.empty()) {
                if (m->thumb && tw < cw - 6) ui.image(raw(m->thumb), {cr.x + 3, ty, tw, th}, {1, 1, 1, 0.9f});
            } else {
                float xa = std::max(cr.x, tlX0), xb = std::min(cr.r(), tlX1);
                int k0 = std::max(0, (int)std::floor((xa - cr.x) / tw)), k1 = (int)std::ceil((xb - cr.x) / tw);
                for (int k = k0; k < k1; k++) {
                    float x0 = cr.x + k * tw;
                    double src = c.srcAt(xToT(x0 + tw / 2));
                    int idx = std::max(0, (int)std::lround(src / m->stripStep));
                    if (idx >= (int)m->strip.size()) {
                        if (!m->stripDone) continue;   // not made yet
                        idx = (int)m->strip.size() - 1;
                    }
                    float tileW = std::min(tw, cr.r() - x0 - 1);   // the last one is cut at the clip's end
                    if (tileW <= 2) continue;
                    ui.image(raw(m->strip[idx]), {x0 + 1, ty, tileW - 1, th}, {1, 1, 1, 0.9f}, 0, 0, (tileW - 1) / tw, 1);
                }
            }
        }
        // waveform
        if (showAudio && cr.h > 26) {
            float aTop = bodyY + vidH, aH = cr.b() - aTop;
            float wy = aTop + aH / 2, wh = aH * 0.45f;
            float xa = std::max(cr.x, tlX0), xb = std::min(cr.r(), tlX1);
            C4 wc = {1, 1, 1, proj.muted[c.track] ? 0.15f : 0.35f};
            for (float px = xa; px < xb; px += 1) {
                double ta = c.srcAt(xToT(px)), tb = c.srcAt(xToT(px + 1));
                size_t ia = (size_t)std::max(0.0, ta * kRate / kPeakFrames), ib = (size_t)std::max(0.0, tb * kRate / kPeakFrames);
                float pk = 0;
                for (size_t i = ia; i <= ib && i < m->peaks.size(); i++) pk = std::max(pk, m->peaks[i]);
                pk *= std::min(1.f, c.fx.volume);
                if (pk > 0.01f) ui.rect({px, wy - pk * wh, 1, pk * wh * 2}, wc);
            }
        }
        // name bar (+ speed badge)
        float nameX = cr.x + 6;
        ui.rect({cr.x, cr.y, cr.w, 17}, dark);
        if (c.speed != 1 && cw > 40) {
            char sb[16];
            snprintf(sb, sizeof(sb), "%gx", std::round(c.speed * 100) / 100);
            float bw = ui.textW(sb) + 8, bx = std::min(cr.r(), tlX1) - bw - 2;
            ui.rect({bx, cr.y + 2, bw, 13}, theme::accent2);
            ui.text(sb, bx + 4, cr.y + 1, rgb(0x101010));
        }
        if (cw > 24) {
            std::string nm = m ? m->name : "(offline)";
            if (c.streams == kAudio) nm += " · áudio";
            if (c.hold > 0) nm += " · congelado";
            if (c.reverse) nm += " · invertido";
            ui.label(nm.c_str(), {std::max(nameX, tlX0 + 4), cr.y, std::min(cr.r(), tlX1) - std::max(nameX, tlX0 + 4) - 4, 17},
                     rgb(0xffffff));
        }
        // fades
        if (c.fx.fadeIn > 0) {
            float fw = (float)(c.fx.fadeIn * pps);
            ui.tri(cr.x, cr.y + 17, cr.x + fw, cr.y + 17, cr.x, cr.b(), {0, 0, 0, 0.35f});
        }
        if (c.fx.fadeOut > 0) {
            float fw = (float)(c.fx.fadeOut * pps);
            ui.tri(cr.r(), cr.y + 17, cr.r() - fw, cr.y + 17, cr.r(), cr.b(), {0, 0, 0, 0.35f});
        }
        ui.popClip();
        if (sel) ui.frame(cr, rgb(0xffffff), 2);
        else ui.frame(cr, {0, 0, 0, 0.5f}, 1);

        if (drag == Drag::None && overTime && cr.hit(in.mx, in.my)) {
            float edge = std::min(8.f, cr.w / 4);
            hoverClip = c.id;
            hoverZone = in.mx < cr.x + edge ? 1 : (in.mx > cr.r() - edge ? 3 : 2);
        }
    }

    // crossfades: a bow tie over the cut, as wide as the transition
    for (auto& c : proj.clips) {
        double d = proj.xfadeOf(c);
        if (d <= 0) continue;
        Rect cr = clipRect(c);
        float x0 = tToX(c.start - d / 2), x1 = tToX(c.start + d / 2), xm = tToX(c.start);
        if (x1 < tlX0 || x0 > tlX1) continue;
        float y0 = cr.y + 17, y1 = cr.b(), ym = (y0 + y1) / 2;
        ui.rect({x0, y0, x1 - x0, y1 - y0}, {0, 0, 0, 0.25f});
        ui.tri(x0, y0, x0, y1, xm, ym, {1, 1, 1, 0.45f});
        ui.tri(x1, y0, xm, ym, x1, y1, {1, 1, 1, 0.45f});
        ui.frame({x0, y0, x1 - x0, y1 - y0}, theme::accent2, 1);
    }

    // bin drag ghost
    bool overTracks = ui.hovered({tlX0, tlTracks.y, tlX1 - tlX0, tlTracks.h});
    if (drag == Drag::Bin && overTracks) {
        Media* m = store.get(dragMedia);
        if (m) {
            double len = m->kind == MediaKind::Image ? 5.0 : m->duration;
            double t = std::max(0.0, xToT(in.mx));
            double d1, d2;
            double s1 = snapTime(t, 0, &d1), s2 = snapTime(t + len, 0, &d2) - len;
            t = d1 <= d2 ? s1 : (d2 < 1e8 ? s2 : t);
            Rect tr = trackRect(trackAtY(in.my));
            Rect g{tToX(t), tr.y + 2, (float)(len * pps), tr.h - 4};
            ui.rect(g, {1, 1, 1, 0.18f});
            ui.frame(g, theme::accent2, 2);
        }
    }
    ui.popClip();

    // playhead
    float phx = tToX(playhead);
    if (phx >= tlX0 - 1 && phx <= tlX1 + 1) {
        // stuck to an edit point: thicker line and head, so you feel the "click" without it locking
        float lw = playheadSnapped ? 3.0f : 1.5f, hw = playheadSnapped ? 9.0f : 7.0f;
        ui.rect({phx - lw / 3, tlRuler.y, lw, tlTracks.b() - tlRuler.y}, theme::accent);
        ui.tri(phx - hw, tlRuler.y, phx + hw, tlRuler.y, phx, tlRuler.y + hw * 10 / 7, theme::accent);
    }

    // markers: a flag on the ruler and a faint line down the tracks
    for (double mk : proj.markers) {
        float mx = tToX(mk);
        if (mx < tlX0 - 6 || mx > tlX1 + 6) continue;
        ui.rect({mx - 0.5f, tlRuler.b(), 1, tlTracks.b() - tlRuler.b()}, {1.f, 0.64f, 0.24f, 0.35f});
        ui.tri(mx - 5, tlRuler.y + 1, mx + 5, tlRuler.y + 1, mx, tlRuler.y + 9, theme::accent2);
    }

    // timecode at the right of the toolbar
    std::string tc = timecode(playhead, proj.fps);
    ui.text(tc.c_str(), tlToolbar.r() - 12, tlToolbar.y + (tlToolbar.h - ui.lineH()) / 2, theme::text, 2);

    // ---- interaction
    if (hoverZone == 1 || hoverZone == 3) ui.cursor = Cursor::SizeWE;
    if (in.pressed[0] && drag == Drag::None) {
        if (ui.hovered(tlRuler) && in.mx >= tlX0) {
            drag = Drag::Scrub;
            if (playing) setPlaying(false);
        } else if (hoverClip) {
            Clip* c = proj.find(hoverClip);
            selClip = hoverClip;
            dragClip = hoverClip;
            dragBefore = proj;
            drag = hoverZone == 1 ? Drag::TrimL : (hoverZone == 3 ? Drag::TrimR : Drag::Move);
            grabOffset = xToT(in.mx) - c->start;
            pressX = in.mx; pressY = in.my;
        } else if (overTracks) {
            selClip = 0;
            drag = Drag::Pan;
            pressX = in.mx;
        }
    }
    if (in.pressed[2] && overTracks && hoverClip) selClip = hoverClip;
    // right click on the tracks or the ruler: context menu at the mouse
    if (in.pressed[1] && drag == Drag::None && in.mx >= tlX0 && (overTracks || ui.hovered(tlRuler))) {
        menuOpen = true;
        menuX = in.mx; menuY = in.my;
        menuClip = overTracks ? hoverClip : 0;
        if (menuClip) selClip = menuClip;
    }

    if (drag == Drag::Scrub) {
        playhead = snapPlayhead(xToT(std::max(in.mx, tlX0)), in.alt, &playheadSnapped);
        if (!in.down[0]) { drag = Drag::None; playheadSnapped = false; }
    } else if (drag == Drag::Pan) {
        if (in.down[0]) { scrollX -= in.mx - pressX; pressX = in.mx; clampScroll(); ui.cursor = Cursor::SizeAll; }
        else drag = Drag::None;
    } else if (drag == Drag::Move || drag == Drag::TrimL || drag == Drag::TrimR) {
        Clip* c = proj.find(dragClip);
        Media* m = c ? store.get(c->mediaId) : nullptr;
        if (!c || !m) { drag = Drag::None; }
        else if (in.down[0]) {
            const Clip* orig = dragBefore.find(dragClip);
            double minLen = 1.0 / proj.fps;
            bool image = m->kind == MediaKind::Image;
            if (drag == Drag::Move) {
                ui.cursor = Cursor::SizeAll;
                if (std::fabs(in.mx - pressX) + std::fabs(in.my - pressY) > 3) {
                    double t = std::max(0.0, xToT(in.mx) - grabOffset);
                    double len = c->length(), d1, d2;
                    double s1 = snapTime(t, c->id, &d1), s2 = snapTime(t + len, c->id, &d2) - len;
                    t = d1 <= d2 ? s1 : (d2 < 1e8 ? s2 : t);
                    c->start = std::max(0.0, proj.snapFrame(t));
                    c->track = trackAtY(in.my);
                }
            } else if (drag == Drag::TrimL) {
                ui.cursor = Cursor::SizeWE;
                double t = snapTime(xToT(in.mx), c->id);
                // can't go before the media's start (or its end, when reversed)
                double lo = image || orig->hold > 0 ? 0.0
                          : orig->reverse ? orig->start - (m->duration - orig->out) / orig->speed
                                          : orig->start - orig->in / orig->speed;
                t = clampv(proj.snapFrame(t), std::max(0.0, lo), orig->end() - minLen);
                *c = orig->window(t, orig->end());
            } else {
                ui.cursor = Cursor::SizeWE;
                double t = snapTime(xToT(in.mx), c->id);
                double hi = image || orig->hold > 0 ? 1e9
                          : orig->reverse ? orig->start + orig->out / orig->speed
                                          : orig->start + (m->duration - orig->in) / orig->speed;
                t = clampv(proj.snapFrame(t), orig->start + minLen, hi);
                *c = orig->window(orig->start, t);
            }
            c->fx.fadeIn = std::min(c->fx.fadeIn, (float)(c->length() / 2));
            c->fx.fadeOut = std::min(c->fx.fadeOut, (float)(c->length() / 2));
        } else {
            const Clip* orig = dragBefore.find(dragClip);
            bool changed = orig && (orig->start != c->start || orig->track != c->track || orig->in != c->in ||
                                    orig->out != c->out || orig->hold != c->hold);
            if (changed) {
                edit::overwrite(proj, c->track, c->start, c->end(), c->id);
                pushUndo(dragBefore);
            }
            drag = Drag::None;
        }
    } else if (drag == Drag::Bin) {
        ui.cursor = Cursor::Hand;
        if (!in.down[0]) {
            if (overTracks) {
                Media* m = store.get(dragMedia);
                if (m) {
                    double len = m->kind == MediaKind::Image ? 5.0 : m->duration;
                    double t = std::max(0.0, xToT(in.mx)), d1, d2;
                    double s1 = snapTime(t, 0, &d1), s2 = snapTime(t + len, 0, &d2) - len;
                    t = d1 <= d2 ? s1 : (d2 < 1e8 ? s2 : t);
                    addToTimeline(m->id, trackAtY(in.my), std::max(0.0, t));
                }
            }
            drag = Drag::None;
        }
    }
}

// Right-click menu. Sections: Clipe (only over a clip) and Frame (the frame under the playhead).
void Editor::drawContextMenu() {
    Input& in = *ui.in;
    const float itemH = 26, headH = 24, pad = 5;
    const Clip* mc = menuClip ? proj.find(menuClip) : nullptr;
    bool clip = mc != nullptr;
    Media* mm = mc ? store.get(mc->mediaId) : nullptr;
    bool canUnlink = mm && mm->hasVideo && mm->hasAudio && mc->streams == (kVideo | kAudio);
    const Clip* prevC = mc ? proj.prevAdjacent(*mc) : nullptr;
    bool speedRow = mm && mm->kind != MediaKind::Image && mc->hold <= 0;
    bool videoClip = mm && mm->hasVideo && (mc->streams & kVideo) && mm->kind != MediaKind::Image && mc->hold <= 0;
    int clipItems = 3 + (canUnlink ? 1 : 0) + (prevC ? 1 : 0) + (videoClip ? 2 : 0);
    bool hasMk = false;
    for (double mk : proj.markers) if (std::fabs(mk - proj.snapFrame(playhead)) < 0.5 / proj.fps) hasMk = true;
    std::string tc = timecode(playhead, proj.fps);
    // Labels as drawn below; the width comes from the font, which differs per system (Segoe UI, Ubuntu, Noto...)
    struct Row { const char* label; const char* key; bool show; };
    const Row rows[] = {
        {"Dividir no playhead", "S", clip},
        {"Excluir", "Del", clip},
        {"Excluir e fechar o buraco", "Shift+Del", clip},
        {"Congelar frame no playhead (2 s)", nullptr, videoClip},
        {mc && mc->reverse ? "Desinverter" : "Inverter (tocar ao contrário)", nullptr, videoClip},
        {"Separar áudio do vídeo", nullptr, canUnlink},
        {mc && mc->xfade > 0 ? "Remover transição" : "Transição com o anterior (0,5 s)", nullptr, prevC != nullptr},
        {"Exportar frame (PNG/JPG)...", nullptr, true},
        {hasMk ? "Remover marcador" : "Adicionar marcador", "M", true},
    };
    const float keyGap = 20, chipPad = 10;
    float mw = 250;
    for (auto& r : rows)
        if (r.show) mw = std::max(mw, 8 + 16 + ui.textW(r.label) + (r.key ? keyGap + ui.textW(r.key) : 0) + 10);
    mw = std::max(mw, 24 + ui.textW("Frame") + keyGap + ui.textW(tc.c_str()));
    const float chipLabelW = std::max(104.f, 20 + ui.textW("Velocidade") + 12), chipMinW = ui.textW("0.25") + chipPad;
    if (speedRow) mw = std::max(mw, chipLabelW + 8 + 4 * 3 + 5 * chipMinW);
    mw = std::ceil(mw);
    float h = pad * 2 + headH + 2 * itemH + (clip ? headH + clipItems * itemH + (speedRow ? itemH + 4 : 0) + 7 : 0);
    float x = std::min(menuX, W - mw - 4), y = std::min(menuY, H - h - 4);
    menuRect = {x, y, mw, h};
    ui.rect({x + 3, y + 4, mw, h}, {0, 0, 0, 0.35f});   // shadow
    ui.rect(menuRect, theme::panel2);
    ui.frame(menuRect, theme::line);
    float cy = y + pad;
    auto header = [&](const char* title, const char* right) {
        Rect r{x + 12, cy, mw - 24, headH};
        ui.label(title, r, theme::accent2);
        if (right) ui.text(right, r.r(), r.y + (r.h - ui.lineH()) / 2, theme::dim, 2);
        cy += headH;
    };
    auto item = [&](const char* label, const char* key, bool enabled) {
        Rect r{x + 4, cy, mw - 8, itemH};
        cy += itemH;
        bool over = enabled && ui.hovered(r);
        if (over) ui.rect(r, theme::btnHot);
        float labelW = r.w - 16 - 10 - (key ? keyGap + ui.textW(key) : 0);
        ui.label(label, {r.x + 16, r.y, labelW, r.h}, enabled ? theme::text : theme::dim);
        if (key) ui.text(key, r.r() - 10, r.y + (r.h - ui.lineH()) / 2, theme::dim, 2);
        return over && in.released[0];
    };
    int pick = 0;
    if (clip) {
        header("Clipe", nullptr);
        if (item("Dividir no playhead", "S", true)) pick = 1;
        if (item("Excluir", "Del", true)) pick = 2;
        if (item("Excluir e fechar o buraco", "Shift+Del", true)) pick = 3;
        if (videoClip && item("Congelar frame no playhead (2 s)", nullptr, true)) pick = 8;
        if (videoClip && item(mc->reverse ? "Desinverter" : "Inverter (tocar ao contrário)", nullptr, true)) pick = 9;
        if (canUnlink && item("Separar áudio do vídeo", nullptr, true)) pick = 5;
        if (prevC && item(mc->xfade > 0 ? "Remover transição" : "Transição com o anterior (0,5 s)", nullptr, true)) pick = 6;
        if (speedRow) {   // speed chips
            static const double sp[] = {0.25, 0.5, 1, 2, 4};
            ui.text("Velocidade", x + 20, cy + (itemH - ui.lineH()) / 2, theme::text);
            float chipX = x + chipLabelW, chipW = (mw - chipLabelW - 8 - 4 * 3) / 5;
            for (int i = 0; i < 5; i++) {
                Rect cr{chipX + i * (chipW + 3), cy + 2, chipW, itemH - 4};
                bool on = std::fabs(mc->speed - sp[i]) < 1e-6, over = ui.hovered(cr);
                ui.rect(cr, on ? theme::accent : (over ? theme::btnHot : theme::btn));
                char l[16];
                snprintf(l, sizeof(l), "%g", sp[i]);
                ui.label(l, cr, on ? rgb(0x101010) : theme::text, 1);
                if (over && in.released[0]) pick = 10 + i;
            }
            cy += itemH + 4;
        }
        cy += 3;
        ui.rect({x + 8, cy, mw - 16, 1}, theme::line);
        cy += 4;
    }
    header("Frame", tc.c_str());
    if (item("Exportar frame (PNG/JPG)...", nullptr, !proj.clips.empty())) pick = 4;
    if (item(hasMk ? "Remover marcador" : "Adicionar marcador", "M", true)) pick = 7;
    if (!pick) return;
    menuOpen = false;
    static const double sp[] = {0.25, 0.5, 1, 2, 4};
    if (pick == 1) splitAtPlayhead();
    else if (pick == 2) deleteSelected(false);
    else if (pick == 3) deleteSelected(true);
    else if (pick == 4) exportFrameDialog();
    else if (pick == 5) unlinkAudio(menuClip);
    else if (pick == 7) toggleMarker();
    else if (pick == 8) freezeAtPlayhead(menuClip);
    else if (pick == 9) toggleReverse(menuClip);
    else if (pick == 6) setTransition(menuClip, mc->xfade > 0 ? 0.f : 0.5f);
    else if (pick >= 10) setClipSpeed(menuClip, sp[pick - 10]);
}

void Editor::drawExportOverlay() {
    ui.rect({0, 0, W, H}, {0, 0, 0, 0.6f});
    Rect box{W / 2 - 230, H / 2 - 90, 460, 180};
    ui.rect(box, theme::panel);
    ui.frame(box, theme::line);
    ui.text("Exportando...", box.x + 20, box.y + 16, theme::text, 0, true);
    ui.label(fileNameOf(exporter.path).c_str(), {box.x + 20, box.y + 46, box.w - 40, 18}, theme::dim);
    float f = exporter.total ? (float)exporter.frame / exporter.total : 0;
    Rect bar{box.x + 20, box.y + 76, box.w - 40, 14};
    ui.rect(bar, theme::panel2);
    ui.rect({bar.x, bar.y, bar.w * f, bar.h}, theme::accent);
    double el = std::max(1e-3, nowSec() - exporter.startedAt);
    double fps = exporter.frame / el;
    double left = fps > 0 ? (exporter.total - exporter.frame) / fps : 0;
    char b[128];
    if (exporter.finalizing) {
        int dots = (int)(nowSec() * 3) % 4;
        snprintf(b, sizeof(b), "100%%   ·   finalizando o arquivo%.*s", dots, "...");
    } else {
        snprintf(b, sizeof(b), "%.0f%%   ·   %.0f fps   ·   faltam %s", f * 100, fps, shortDuration(left).c_str());
    }
    ui.text(b, box.x + 20, box.y + 98, theme::text);
    if (!exporter.finalizing && ui.button("Cancelar", {box.r() - 120, box.b() - 44, 100, 30})) {
        exporter.cancel();
        setStatus("Export cancelado");
        renderedT = -1;
    }
}

void Editor::drawStatus() {
    double age = nowSec() - statusTime;
    if (status.empty() || age > 5) return;
    float a = (float)clampv(5 - age, 0.0, 1.0);
    float w = std::min(W * 0.5f, ui.textW(status.c_str()) + 30);
    Rect r{rPreview.x + (rPreview.w - w) / 2, rPreview.y + 16, w, 30};
    ui.rect(r, {0.08f, 0.08f, 0.1f, 0.88f * a});
    ui.rect({r.x, r.b() - 2, r.w, 2}, statusError ? C4{1, 0.3f, 0.3f, a} : C4{1, 0.64f, 0.24f, a});
    ui.label(status.c_str(), r.pad(10), {1, 1, 1, a}, 1);
}
