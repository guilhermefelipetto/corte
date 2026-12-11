#include "project.h"
#include <sstream>

float Clip::fade(double t) const {
    double f = 1;
    t = clampv(t, start, end());   // a crossfade shows a clip a little past its edges
    if (fx.fadeIn > 0) f = std::min(f, (t - start) / fx.fadeIn);
    if (fx.fadeOut > 0) f = std::min(f, (end() - t) / fx.fadeOut);
    return (float)clampv(f, 0.0, 1.0);
}

double Project::duration() const {
    double d = 0;
    for (auto& c : clips) d = std::max(d, c.end());
    return d;
}

Clip* Project::find(int id) {
    for (auto& c : clips) if (c.id == id) return &c;
    return nullptr;
}
const Clip* Project::find(int id) const {
    for (auto& c : clips) if (c.id == id) return &c;
    return nullptr;
}

const Clip* Project::clipAt(int track, double t) const {
    for (auto& c : clips)
        if (c.track == track && t >= c.start - 1e-9 && t < c.end() - 1e-9) return &c;
    return nullptr;
}

static const double kTouch = 1e-4;

const Clip* Project::prevAdjacent(const Clip& c) const {
    for (auto& o : clips)
        if (o.track == c.track && o.id != c.id && std::fabs(o.end() - c.start) < kTouch) return &o;
    return nullptr;
}

const Clip* Project::nextAdjacent(const Clip& c) const {
    for (auto& o : clips)
        if (o.track == c.track && o.id != c.id && std::fabs(o.start - c.end()) < kTouch) return &o;
    return nullptr;
}

double Project::xfadeOf(const Clip& c, const Clip** prev) const {
    if (prev) *prev = nullptr;
    if (c.xfade <= 0) return 0;
    const Clip* p = prevAdjacent(c);
    if (!p) return 0;
    if (prev) *prev = p;
    return std::min({(double)c.xfade, p->length(), c.length()});
}

int piecesAt(const Project& p, int track, double t, Piece out[2]) {
    const Clip* c = p.clipAt(track, t);
    if (!c) return 0;
    const Clip* prev = nullptr;
    double d = p.xfadeOf(*c, &prev);
    if (d > 0 && t < c->start + d / 2) {   // first half of a crossfade into c
        out[0] = {prev, prev->srcAt(t), 1};
        out[1] = {c, c->srcAt(t), (float)clampv((t - (c->start - d / 2)) / d, 0.0, 1.0)};
        return 2;
    }
    out[0] = {c, c->srcAt(t), 1};
    if (const Clip* n = p.nextAdjacent(*c)) {
        double dn = p.xfadeOf(*n);
        if (dn > 0 && t >= c->end() - dn / 2) {   // second half of a crossfade out of c
            out[1] = {n, n->srcAt(t), (float)clampv((t - (n->start - dn / 2)) / dn, 0.0, 1.0)};
            return 2;
        }
    }
    return 1;
}

namespace edit {

void overwrite(Project& p, int track, double a, double b, int except) {
    const double eps = 1e-6;
    std::vector<Clip> added;
    for (size_t i = 0; i < p.clips.size();) {
        Clip& c = p.clips[i];
        if (c.track != track || c.id == except) { i++; continue; }
        double s = c.start, e = c.end();
        if (e <= a + eps || s >= b - eps) { i++; continue; }
        if (s >= a - eps && e <= b + eps) { p.clips.erase(p.clips.begin() + i); continue; }
        if (s < a && e > b) {
            Clip r = c.window(b, e);
            r.id = p.nextClipId++;
            r.fx.fadeIn = 0;
            r.xfade = 0;
            added.push_back(r);
            c = c.window(s, a);
            c.fx.fadeOut = 0;
        } else if (s < a) {
            c = c.window(s, a);
        } else {
            c = c.window(b, e);
        }
        i++;
    }
    p.clips.insert(p.clips.end(), added.begin(), added.end());
}

int addClip(Project& p, const Media& m, int track, double start) {
    Clip c;
    c.id = p.nextClipId++;
    c.mediaId = m.id;
    c.track = clampv(track, 0, p.tracks - 1);
    c.start = std::max(0.0, p.snapFrame(start));
    c.in = 0;
    c.out = m.kind == MediaKind::Image ? 5.0 : std::max(1.0 / p.fps, m.duration);
    overwrite(p, c.track, c.start, c.end(), 0);
    p.clips.push_back(c);
    return c.id;
}

int split(Project& p, int clipId, double t) {
    Clip* c = p.find(clipId);
    if (!c) return 0;
    t = p.snapFrame(t);
    if (t <= c->start + 0.5 / p.fps || t >= c->end() - 0.5 / p.fps) return 0;
    Clip r = c->window(t, c->end());
    r.id = p.nextClipId++;
    r.fx.fadeIn = 0;
    r.xfade = 0;
    *c = c->window(c->start, t);
    c->fx.fadeOut = 0;
    p.clips.push_back(r);
    return r.id;
}

void remove(Project& p, int clipId, bool ripple) {
    Clip* c = p.find(clipId);
    if (!c) return;
    int track = c->track;
    double s = c->start, len = c->length();
    p.clips.erase(p.clips.begin() + (c - p.clips.data()));
    if (ripple)
        for (auto& o : p.clips)
            if (o.track == track && o.start >= s - 1e-6) o.start = std::max(0.0, o.start - len);
}

double trackEnd(const Project& p, int track) {
    double e = 0;
    for (auto& c : p.clips) if (c.track == track) e = std::max(e, c.end());
    return e;
}

void setSpeed(Project& p, int clipId, double speed) {
    Clip* c = p.find(clipId);
    if (!c || c->hold > 0) return;
    speed = clampv(speed, kMinSpeed, kMaxSpeed);
    if (std::fabs(speed - 1) < 0.005) speed = 1;
    // keep at least one frame on the timeline
    double minLen = 1.0 / p.fps;
    if ((c->out - c->in) / speed < minLen) speed = (c->out - c->in) / minLen;
    c->speed = speed;
    c->fx.fadeIn = std::min(c->fx.fadeIn, (float)(c->length() / 2));
    c->fx.fadeOut = std::min(c->fx.fadeOut, (float)(c->length() / 2));
    overwrite(p, c->track, c->start, c->end(), c->id);
}

static bool trackFree(const Project& p, int track, double a, double b) {
    for (auto& o : p.clips)
        if (o.track == track && o.end() > a + 1e-6 && o.start < b - 1e-6) return false;
    return true;
}

int freezeFrame(Project& p, int clipId, double t, double seconds) {
    Clip* c = p.find(clipId);
    if (!c || t < c->start - 1e-9 || t >= c->end() - 1e-9) return 0;
    t = p.snapFrame(t);
    int track = c->track;
    double src = c->srcAt(t);
    if (c->reverse) src -= 0.25 / p.fps;   // the frame just before `out`, like the preview shows
    Clip still = *c;
    if (t > c->start + 0.5 / p.fps) split(p, clipId, t);
    for (auto& o : p.clips)
        if (o.track == track && o.start >= t - 1e-6) o.start += seconds;
    still.id = p.nextClipId++;
    still.start = t;
    still.in = still.out = src;
    still.hold = seconds;
    still.speed = 1;
    still.reverse = false;
    still.xfade = 0;
    still.streams = kVideo;
    still.fx.fadeIn = still.fx.fadeOut = 0;
    p.clips.push_back(still);
    return still.id;
}

int unlinkAudio(Project& p, int clipId) {
    Clip* c = p.find(clipId);
    if (!c || c->streams != (kVideo | kAudio)) return 0;
    int dest = -1;
    // nearest free track below (audio usually sits under the picture), then above
    for (int t = c->track - 1; t >= 0 && dest < 0; t--) if (trackFree(p, t, c->start, c->end())) dest = t;
    for (int t = c->track + 1; t < p.tracks && dest < 0; t++) if (trackFree(p, t, c->start, c->end())) dest = t;
    if (dest < 0) {
        if (p.tracks >= kMaxTracks) return 0;
        dest = p.tracks++;
        p.hidden[dest] = p.muted[dest] = false;
    }
    Clip a = *c;
    a.id = p.nextClipId++;
    a.track = dest;
    a.streams = kAudio;
    c->streams = kVideo;
    p.clips.push_back(a);
    return a.id;
}

}  // namespace edit

// Text format, one record per line, key=value tokens (paths go last, rest of line).
bool saveProject(const Project& p, MediaStore& store, const std::wstring& path, std::string& err) {
    std::ostringstream o;
    o.precision(10);
    o << "corte 1\n";
    o << "project w=" << p.width << " h=" << p.height << " fps=" << p.fps << " tracks=" << p.tracks
      << " locked=" << (p.formatLocked ? 1 : 0) << " nextclip=" << p.nextClipId << "\n";
    for (int t = 0; t < p.tracks; t++)
        o << "track i=" << t << " hidden=" << (p.hidden[t] ? 1 : 0) << " muted=" << (p.muted[t] ? 1 : 0) << "\n";
    for (auto& m : store.items) o << "media id=" << m->id << " path=" << narrow(m->path) << "\n";
    for (double t : p.markers) o << "marker t=" << t << "\n";
    for (auto& c : p.clips) {
        o << "clip id=" << c.id << " media=" << c.mediaId << " track=" << c.track << " start=" << c.start
          << " in=" << c.in << " out=" << c.out << " opacity=" << c.fx.opacity << " volume=" << c.fx.volume
          << " scale=" << c.fx.scale << " posx=" << c.fx.posX << " posy=" << c.fx.posY
          << " bright=" << c.fx.brightness << " contrast=" << c.fx.contrast << " sat=" << c.fx.saturation
          << " fadein=" << c.fx.fadeIn << " fadeout=" << c.fx.fadeOut << " speed=" << c.speed
          << " pitch=" << (c.keepPitch ? 1 : 0) << " xfade=" << c.xfade << " streams=" << (int)c.streams
          << " hold=" << c.hold << " reverse=" << (c.reverse ? 1 : 0);
        if (!c.fx.effect.empty()) {   // spaces would end the token: stored as |
            std::string e = c.fx.effect;
            for (auto& ch : e) if (ch == ' ') ch = '|';
            o << " effect=" << e << " amount=" << c.fx.effectAmount;
        }
        o << "\n";
    }
    FILE* f = plat::open(path, "wb");
    if (!f) { err = "não consegui escrever o arquivo"; return false; }
    std::string text = o.str();
    bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    ok = fclose(f) == 0 && ok;
    if (!ok) err = "não consegui escrever o arquivo";
    return ok;
}

bool loadProject(Project& p, MediaStore& store, const std::wstring& path, std::string& err) {
    FILE* fp = plat::open(path, "rb");
    if (!fp) { err = "não consegui abrir o arquivo"; return false; }
    std::string text;
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, fp)) > 0) text.append(buf, got);
    fclose(fp);
    std::istringstream f(text);
    std::string line;
    std::getline(f, line);
    if (line.rfind("corte", 0) != 0) { err = "não é um projeto do Corte"; return false; }
    Project np;
    std::unordered_map<int, int> remap;   // file media id -> store media id
    std::vector<std::string> missing;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string kind = line.substr(0, line.find(' '));
        std::unordered_map<std::string, std::string> kv;
        size_t pos = line.find(' ');
        while (pos != std::string::npos && pos < line.size()) {
            size_t s = pos + 1;
            size_t eq = line.find('=', s);
            if (eq == std::string::npos) break;
            std::string key = line.substr(s, eq - s);
            if (key == "path") { kv[key] = line.substr(eq + 1); break; }
            size_t e = line.find(' ', eq);
            kv[key] = line.substr(eq + 1, e == std::string::npos ? std::string::npos : e - eq - 1);
            pos = e;
        }
        auto num = [&](const char* k, double d) { auto it = kv.find(k); return it == kv.end() ? d : atof(it->second.c_str()); };
        if (kind == "project") {
            np.width = (int)num("w", 1920); np.height = (int)num("h", 1080); np.fps = num("fps", 60);
            np.tracks = clampv((int)num("tracks", 4), 1, kMaxTracks);
            np.formatLocked = num("locked", 0) != 0;
            np.nextClipId = (int)num("nextclip", 1);
        } else if (kind == "track") {
            int i = (int)num("i", -1);
            if (i >= 0 && i < kMaxTracks) { np.hidden[i] = num("hidden", 0) != 0; np.muted[i] = num("muted", 0) != 0; }
        } else if (kind == "media") {
            int id = (int)num("id", 0);
            std::wstring mp = widen(kv["path"]);
            Media* existing = nullptr;
            for (auto& m : store.items) if (_wcsicmp(m->path.c_str(), mp.c_str()) == 0) existing = m.get();
            if (!existing) {
                std::string e2;
                existing = store.import(mp, e2);
                if (!existing) missing.push_back(fileNameOf(mp));
            }
            if (existing) remap[id] = existing->id;
        } else if (kind == "marker") {
            np.markers.push_back(std::max(0.0, num("t", 0)));
        } else if (kind == "clip") {
            Clip c;
            c.id = (int)num("id", 0);
            int mid = (int)num("media", 0);
            if (!remap.count(mid)) continue;
            c.mediaId = remap[mid];
            c.track = clampv((int)num("track", 0), 0, kMaxTracks - 1);
            c.start = num("start", 0); c.in = num("in", 0); c.out = num("out", 1);
            c.fx.opacity = (float)num("opacity", 1); c.fx.volume = (float)num("volume", 1);
            c.fx.scale = (float)num("scale", 1); c.fx.posX = (float)num("posx", 0); c.fx.posY = (float)num("posy", 0);
            c.fx.brightness = (float)num("bright", 0); c.fx.contrast = (float)num("contrast", 1);
            c.fx.saturation = (float)num("sat", 1);
            c.fx.fadeIn = (float)num("fadein", 0); c.fx.fadeOut = (float)num("fadeout", 0);
            c.speed = clampv(num("speed", 1), edit::kMinSpeed, edit::kMaxSpeed);
            c.keepPitch = num("pitch", 1) != 0;
            c.xfade = (float)std::max(0.0, num("xfade", 0));
            c.streams = (uint8_t)clampv((int)num("streams", 3), 1, 3);
            c.hold = std::max(0.0, num("hold", 0));
            c.reverse = num("reverse", 0) != 0;
            if (kv.count("effect")) {
                c.fx.effect = kv["effect"];
                for (auto& ch : c.fx.effect) if (ch == '|') ch = ' ';
                c.fx.effectAmount = (float)clampv(num("amount", 1), 0.0, 1.0);
            }
            np.clips.push_back(c);
            np.nextClipId = std::max(np.nextClipId, c.id + 1);
        }
    }
    std::sort(np.markers.begin(), np.markers.end());
    p = np;
    if (!missing.empty()) {
        err = "arquivos não encontrados: ";
        for (size_t i = 0; i < missing.size(); i++) err += (i ? ", " : "") + missing[i];
    }
    return true;
}
