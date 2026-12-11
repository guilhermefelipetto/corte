#pragma once
#include "media.h"

constexpr int kMaxTracks = 8;

struct ClipFx {
    float opacity = 1, volume = 1;
    float scale = 1, posX = 0, posY = 0;          // pos in fractions of the frame (-1..1)
    float brightness = 0, contrast = 1, saturation = 1;
    float fadeIn = 0, fadeOut = 0;               // seconds
    std::string effect;                          // effects\\<name>.hlsl ("" = none)
    float effectAmount = 1;
};

enum : uint8_t { kVideo = 1, kAudio = 2 };

struct Clip {
    int id = 0, mediaId = 0, track = 0;
    double start = 0;      // position on the timeline
    double in = 0, out = 0; // media range used
    double speed = 1;      // 0.25..4; the timeline length is (out - in) / speed
    bool keepPitch = true; // speed != 1: time-stretch the audio (same pitch) instead of resampling it
    float xfade = 0;       // crossfade (s) from the clip that ends exactly where this one starts, centered on the cut
    uint8_t streams = kVideo | kAudio;   // after "Separar áudio": the video part keeps kVideo, the new clip kAudio
    double hold = 0;       // > 0: freeze frame showing media time `in` for `hold` seconds (no sound)
    bool reverse = false;  // plays its media range backwards
    ClipFx fx;
    double length() const { return hold > 0 ? hold : (out - in) / speed; }
    double end() const { return start + length(); }
    // media time shown at timeline time t
    double srcAt(double t) const {
        if (hold > 0) return in;
        return reverse ? out - (t - start) * speed : in + (t - start) * speed;
    }
    // This clip cut down (or extended) to the timeline window [ta, tb), same mapping time -> media
    Clip window(double ta, double tb) const {
        Clip r = *this;
        r.start = ta;
        if (hold > 0) r.hold = tb - ta;
        else if (reverse) { r.in = srcAt(tb); r.out = srcAt(ta); }
        else { r.in = srcAt(ta); r.out = srcAt(tb); }
        return r;
    }
    // 0..1 multiplier from the fades at timeline time t
    float fade(double t) const;
};

struct Project {
    int width = 1920, height = 1080;
    double fps = 60;
    int tracks = 4;
    bool hidden[kMaxTracks] = {};
    bool muted[kMaxTracks] = {};
    bool formatLocked = false;   // user picked a format (otherwise the first video sets it)
    std::vector<Clip> clips;
    std::vector<double> markers;   // timeline times (M), sorted
    int nextClipId = 1;

    double duration() const;
    Clip* find(int id);
    const Clip* find(int id) const;
    const Clip* clipAt(int track, double t) const;
    double snapFrame(double t) const { return std::round(t * fps) / fps; }
    // Clips touching c on its track (end == start), for transitions.
    const Clip* prevAdjacent(const Clip& c) const;
    const Clip* nextAdjacent(const Clip& c) const;
    // c's crossfade with the previous clip, clamped to both lengths; 0 when there is no adjacent clip.
    double xfadeOf(const Clip& c, const Clip** prev = nullptr) const;
};

// What a track shows at time t: one clip, or two during a crossfade (b drawn over a with b's alpha).
struct Piece {
    const Clip* c = nullptr;
    double src = 0;     // media time
    float alpha = 1;
};
int piecesAt(const Project& p, int track, double t, Piece out[2]);

namespace edit {
// Clears [a,b) on a track (trims/splits/removes whatever is there), skipping clip `except`.
void overwrite(Project& p, int track, double a, double b, int except);
int addClip(Project& p, const Media& m, int track, double start);
int split(Project& p, int clipId, double t);   // returns new right-hand clip id or 0
void remove(Project& p, int clipId, bool ripple);
double trackEnd(const Project& p, int track);
constexpr double kMinSpeed = 0.25, kMaxSpeed = 4;
// Changes the speed keeping the media range; the clip gets longer/shorter and clears what it now covers.
void setSpeed(Project& p, int clipId, double speed);
// Splits a video's audio into its own clip on a free track (adds a track if needed). Returns its id or 0.
int unlinkAudio(Project& p, int clipId);
// Freezes the frame at t on that clip's track: splits there, inserts a `seconds` long still and pushes
// the rest of the track right. Returns the still's id or 0.
int freezeFrame(Project& p, int clipId, double t, double seconds);
}

bool saveProject(const Project& p, MediaStore& store, const std::wstring& path, std::string& err);
bool loadProject(Project& p, MediaStore& store, const std::wstring& path, std::string& err);
