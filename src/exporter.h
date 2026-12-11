#pragma once
#include "engine.h"

struct IMFSinkWriter;

// MP4 export: composite on GPU -> NV12 on GPU -> H.264 + AAC.
// D3D11: Media Foundation sink writer, NVENC MFT fed straight from GPU textures (win/exporter_mf.cpp).
// GL: FFmpeg, h264_nvenc when there is an NVIDIA GPU, else libx264 / the best H.264 encoder found (sdl/exporter_ff.cpp).
class Exporter {
public:
    bool begin(Gpu& g, Engine& e, const Project& p, const std::wstring& path, std::string& err, double rangeEnd = -1);
    // Encodes frames until `budgetSec` elapses. Returns false once finished or failed.
    bool step(double budgetSec);
    void cancel();   // ignored while finalizing (the file is almost done, nothing to save)
    bool active = false, failed = false, done = false;
    bool finalizing = false;   // all frames sent; the encoder is draining and the MP4 index is being written
    int frame = 0, total = 0;
    double startedAt = 0, elapsed = 0, sentAt = 0;
    std::string error;
    std::wstring path;
    int kbps = 0;            // fixed-bitrate fallback; also the base of the quality-mode ceiling
    static constexpr int kQuality = 80, kQualityFloor = 20;
    bool qualityMode = false;   // constant quality (env CORTE_CBR forces the old fixed bitrate)
    int quality = 0, qualityMin = 0, capKbps = 0;
    double avgMbps = 0;      // of the finished file
    // Sample mode (size estimate): when set before begin(), encodes only these timeline times, back to back,
    // video only, and logs nothing.
    std::vector<double> sampleTimes;
    bool noAudio = false;    // video stream only (proxies)
    int gopFrames = 0;       // > 0: keyframe every N frames (proxies: fast seeking); 0 = encoder default (1 s)
    int qualityTarget = kQuality;
    bool gpuInput = false;   // encoder fed straight from GPU textures (else NV12 read back through RAM)
    bool allowGpuInput = true;   // false forces the RAM path (selftest; env CORTE_SYSMEM does the same)
    // seconds spent per stage (profiling, logged at the end)
    double tDecode = 0, tReadback = 0, tCopy = 0, tWrite = 0, tAudio = 0;
    ~Exporter();

private:
    Gpu* gpu = nullptr;
    Engine* eng = nullptr;
    Project proj;
    RenderTarget yRT, uvRT;
    long long audioWritten = 0;
    std::vector<float> mixBuf;
    int guardLogs = 0;
    bool writeFrame(int i, bool rendered = false);   // rendered: eng->comp already holds the frame
    bool writeAudioUntil(double t);
    void release();
#ifdef CORTE_D3D11
    IMFSinkWriter* sw = nullptr;
    unsigned long vStream = 0, aStream = 0;
    ComPtr<ID3D11Texture2D> yStage, uvStage;
    std::future<long> finalizeJob;   // HRESULT of IMFSinkWriter::Finalize, run off the UI thread
    std::vector<int16_t> pcm16;
    struct Slot {   // one NV12 texture the encoder can hold on to
        ComPtr<ID3D11Texture2D> tex;
        RenderTarget y, uv;   // only rtv/w/h used: plane views of tex
        unsigned long baseRef = 0;
    };
    std::vector<std::unique_ptr<Slot>> slots;
    Slot* newSlot();
    bool slotFree(Slot* s) const;
    Slot* freeSlot();
    bool openWriter(bool gpuInput, unsigned num, unsigned den, std::string& err);
    ComPtr<IUnknown> codec;   // ICodecAPI of the video encoder, to lower the quality live
    unsigned long long guardBytes = 0, guardSamples = 0;
    double guardRate = 0;
    void rateGuard();
#else
    struct FF;                       // FFmpeg encoder + muxer state
    std::shared_ptr<FF> ff;
    std::future<int> finalizeJob;    // flush + trailer, run off the UI thread
    std::future<void> closing;       // a cancelled encoder being closed off the UI thread (NVENC: ~25-150 ms)
    std::vector<uint8_t> yBuf, uvBuf;
#endif
};

// Predicts the exported file size before exporting. Constant quality makes the size depend on the content,
// so it encodes ~8 one-second samples spread over the timeline with the real encoder settings, on its own
// Engine (the preview's decoders stay put), in small slices per UI frame.
class SizeEstimator {
public:
    void init(Gpu& g, MediaStore& s) { gpu = &g; eng.init(g, s); }
    // Call every idle UI frame. Restarts (after a short pause) whenever `hash` changes.
    void update(const Project& p, uint64_t hash, double budgetSec);
    void pause();      // a real export or playback is starting: drop the run, redo it later
    void shutdown();
    bool working() const { return dirty || ex.active || opening.valid(); }
    double mb = -1;    // last estimate in MB (-1: none yet / empty timeline)
    double sampledSec = 0, lastRunSec = 0;
    static constexpr int kSegments = 8;

private:
    Gpu* gpu = nullptr;
    Engine eng;
    Exporter ex;
    uint64_t hash = 0, runHash = 0;
    bool dirty = false;
    double due = 0, dur = 0, runStart = 0;
    std::wstring tmp;
    std::future<std::string> opening;   // ex.begin() running on a worker; "" = ok
    void start(const Project& p);
    void finish();
};

// Makes proxies in the background, one media at a time, with the regular exporter on its own Engine:
// <= 960x540, keyframe every 0.25 s, video only. They live in `dir` named after the source (path, size, date),
// so they are made once and reused next time; ones unused for 30 days are deleted at startup.
class ProxyMaker {
public:
    std::wstring dir;   // empty: disabled
    void init(Gpu& g, MediaStore& s, const std::wstring& folder);
    // mode: 0 off, 1 videos above 1440p, 2 every video. Call every UI frame (not while exporting).
    void update(int mode, double budgetSec);
    void pause();       // a real export is starting: drop the current one (made again later)
    void shutdown();
    bool working() const { return cur != 0; }
    std::string finished;   // name of the last one done (the editor shows it, then clears it)
    static bool wants(const Media& m, int mode);

private:
    Gpu* gpu = nullptr;
    MediaStore* store = nullptr;
    Engine eng;
    Exporter ex;
    int cur = 0;
    std::wstring tmp, out;
    std::future<std::string> opening;
    std::wstring pathFor(const Media& m) const;
    void start(Media& m);
    void finish();
};
