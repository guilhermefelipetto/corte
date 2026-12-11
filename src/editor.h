#pragma once
#include "exporter.h"
#include "audio_out.h"
#include "ui.h"

class Editor {
public:
    Gpu* gpu = nullptr;
    HWND hwnd = nullptr;
    MediaStore store;
    Engine eng;
    AudioOut audio;
    Exporter exporter;
    SizeEstimator est;     // "Tamanho estimado" in the export panel
    FilmstripMaker strips; // frames along the clips in the timeline
    ProxyMaker proxies;    // light copies of heavy videos for the preview
    int proxyMode = 1;     // 0 off, 1 above 1440p, 2 every video (saved in %LOCALAPPDATA%\\Corte\\config.txt)
    UI ui;
    Project proj;

    double playhead = 0;
    bool playing = false;
    double playRate = 1;   // J/K/L: negative = backwards; audio only at 1x
    int selClip = 0;
    int selMedia = 0;
    bool snapOn = true;
    float pps = 60;        // timeline zoom (pixels per second)
    float scrollX = 0;     // timeline horizontal scroll (pixels)

    bool init(Gpu& g, HWND wnd, std::string& err);
    void shutdown();
    // Update + draw one UI frame into rtv (physical pixels pw x ph).
    // target: null = the window's back buffer
    void frame(Input& in, RenderTarget* target, int pw, int ph, float scale);
    bool busy() const;     // wants continuous frames (playing / exporting / decoding)
    std::wstring title() const;
    bool confirmClose();

    // actions (also used by --selftest)
    void importFiles(const std::vector<std::wstring>& files);
    int addToTimeline(int mediaId, int track, double start);
    void pushUndo();
    void pushUndo(const Project& before);
    void undo();
    void redo();
    void setPlaying(bool on);
    void togglePlay();             // space / play button: 1x
    void shuttle(int dir);         // L (+1) / J (-1): start that way, or double the speed (up to 8x)
    void toggleMarker();           // M at the playhead
    // Autosave: every 20 s with unsaved changes, into %LOCALAPPDATA%\Corte\autosave\autosave_<pid>.corte;
    // deleted on a normal exit. After a crash the next start offers to recover it.
    std::wstring autosaveFile;
    void autosaveTick(bool force = false);
    bool recoverAutosave();        // asks the user; true if a project was recovered
    void seek(double t);
    void splitAtPlayhead();
    void deleteSelected(bool ripple);
    void setClipSpeed(int clipId, double speed);
    void unlinkAudio(int clipId);
    void setTransition(int clipId, float seconds);
    void freezeAtPlayhead(int clipId);   // clipId 0: the top video clip under the playhead
    void toggleReverse(int clipId);
    bool saveTo(const std::wstring& path);
    bool openFrom(const std::wstring& path);
    void newProject();
    void startExport(const std::wstring& path);
    bool exportFrame(double t, const std::wstring& path);   // composite at t -> PNG/JPG at project size

    // right-click menu on the timeline
    bool menuOpen = false;
    float menuX = 0, menuY = 0;
    int menuClip = 0;      // clip under the mouse when it opened (0 = empty area / ruler)
    Rect menuRect;         // last drawn bounds (clicks outside close it)
    void setStatus(const std::string& s, bool error = false);
    void renderPreview(bool force = false);
    void fitZoom();

private:
    enum class Drag { None, Scrub, Move, TrimL, TrimR, Bin, BinPending, Pan };
    Drag drag = Drag::None;
    int dragClip = 0, dragMedia = 0;
    double grabOffset = 0;
    float pressX = 0, pressY = 0;
    Project dragBefore;
    std::vector<Project> undoStack, redoStack;
    double playStartPos = 0, playStartWall = 0, audioPos = 0;
    std::vector<float> mixBuf;
    std::wstring projectPath, lastExport;
    uint64_t savedHash = 0, renderedHash = 0;
    double renderedT = -1;
    bool previewPending = false;   // preview shows an approximate frame, still decoding toward the exact one
    std::string status;
    bool statusError = false;
    double statusTime = -100;
    double lastCollect = 0;
    double lastAutosave = 0;
    double lastEffectScan = 0;
    uint64_t autosaveHash = 0;
    float binScroll = 0;
    float inspScroll = 0;
    int inspClip = -1;
    int speedPending = 0;   // speed slider being dragged: the overlap with neighbours is resolved on release

    // per-frame layout
    float W = 0, H = 0;
    Rect rTop, rBin, rPreview, rInspector, rTimeline;
    Rect tlToolbar, tlRuler, tlTracks;
    float tlX0 = 0, tlX1 = 0, trackH = 56;

    uint64_t hashProject() const;
    void layout();
    void handleKeys(Input& in);
    void updatePlayback();
    void drawTopBar();
    void drawBin();
    void drawPreview();
    void drawInspector();
    void drawTimeline();
    void drawExportOverlay();
    void drawContextMenu();
    void drawStatus();

    float tToX(double t) const { return tlX0 + (float)(t * pps) - scrollX; }
    double xToT(float x) const { return (x - tlX0 + scrollX) / pps; }
    Rect trackRect(int track) const;
    int trackAtY(float y) const;
    Rect clipRect(const Clip& c) const;
    double snapTime(double t, int excludeClip, double* dist = nullptr) const;
    double snapPlayhead(double t, bool noSnap, bool* snapped) const;
    bool playheadSnapped = false;   // scrubbing and stuck to an edit point (drawn thicker)
    void clampScroll();
    void zoomAt(float factor, float mx);


    // dialogs
    void importDialog();
    void openDialog();
    bool saveDialog(bool saveAs);
    void exportDialog();
    void exportFrameDialog();
};

std::wstring effectsFolder();
