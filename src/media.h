#pragma once
#include "gpu.h"

struct IMFSourceReader;
struct IMFDXGIDeviceManager;   // Media Foundation's DXVA device (D3D11 build); always null in the GL build

constexpr int kRate = 48000;       // internal audio rate (stereo float)
constexpr int kPeakFrames = 480;   // one waveform peak per 10 ms

enum class MediaKind { Video, Audio, Image };

// Decoded audio (interleaved stereo int16 @ kRate) kept in a temporary file mapped into memory: the OS pages
// in only the parts being played/exported and drops them again when RAM is needed, so a 1 h recording no
// longer costs 1.4 GB of RAM. The file is deleted when this is destroyed (or the process dies).
struct AudioCache {
    const int16_t* data = nullptr;
    size_t frames = 0;
    ~AudioCache();
#ifdef _WIN32
    HANDLE file = INVALID_HANDLE_VALUE, map = nullptr;
#else
    int fd = -1;
    size_t bytes = 0;
#endif
};

// Writes stereo float frames into a new AudioCache (temp file), then maps it.
class AudioCacheWriter {
public:
    explicit AudioCacheWriter(const wchar_t* tag);
    ~AudioCacheWriter();
    bool ok() const;
    void put(float l, float r);
    size_t frames() const { return count; }
    std::unique_ptr<AudioCache> finish();   // nullptr on failure

private:
#ifdef _WIN32
    HANDLE file = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
    std::vector<int16_t> buf;
    size_t count = 0;
    bool failed = false;
    void flush();
};

struct Media {
    int id = 0;
    std::wstring path;
    std::string name;
    MediaKind kind = MediaKind::Video;
    bool hasVideo = false, hasAudio = false;
    int width = 0, height = 0;
    double fps = 0, duration = 0;       // duration 0 for still images
    // Audio, filled by a background thread (audioState: 0 decoding, 1 ready, -1 none/failed).
    std::unique_ptr<AudioCache> pcm;    // decoded audio (on disk, mapped); null while decoding / none
    size_t audioFrames() const { return pcm ? pcm->frames : 0; }
    std::vector<float> peaks;           // max |sample| per kPeakFrames
    std::atomic<int> audioState{-1};
    ViewRef thumb;
    int thumbW = 0, thumbH = 0;
    ViewRef image;                      // still images (BGRA)
    // Filmstrip for the timeline: frame k shows media time k * stripStep. Filled by FilmstripMaker.
    std::vector<ViewRef> strip;
    double stripStep = 0;
    bool stripDone = false;
    // Proxy: a light copy (<= 960x540, keyframe every 0.25 s) the preview uses instead; export never does.
    std::wstring proxyPath;
    int proxyState = 0;          // 0 none, 1 being made, 2 ready, -1 failed
    float proxyProgress = 0;
};

// A copy of one decoded frame that outlives the decoder moving on (backwards playback keeps a chunk of them).
struct FrameSlot {
    double t = -1;        // media time
    size_t bytes = 0;
#ifdef CORTE_D3D11
    ComPtr<ID3D11Texture2D> a, b;   // b only when Y and UV live in separate textures (software decode)
    ComPtr<ID3D11ShaderResourceView> sy, suv;
    GpuView* viewY() { return sy.Get(); }
    GpuView* viewUV() { return suv.Get(); }
#else
    // The decoded picture stays in RAM; it is uploaded when shown (GL calls only happen on the UI thread).
    std::shared_ptr<void> frame;    // AVFrame
    ViewRef y, uv;
    bool dirty = false;
    Gpu* gpu = nullptr;
    GpuView* viewY();
    GpuView* viewUV();
#endif
};

// Decodes one video stream into GPU textures (Y + interleaved UV planes, sampled by the layer shader).
// D3D11: Media Foundation with DXVA when possible. GL: FFmpeg (hardware decode when available), uploaded lazily.
// frameAt() may run on a worker thread; srvY()/srvUV() only on the UI thread.
class VideoDecoder {
public:
    ~VideoDecoder();
    bool open(Gpu& gpu, IMFDXGIDeviceManager* mgr, const std::wstring& path, std::string& err);
    // Makes the frame covering time t (seconds, media time) current. Returns false if no frame at all.
    // With a deadline (nowSec() value) it may stop early, leaving the closest frame decoded so far
    // current; calling again with the same/nearby t resumes from there instead of seeking again.
    bool frameAt(double t, double deadline = 0);
    bool covers(double t) const;   // current frame is exactly the one for t
    double position() const { return have ? cur : -1; }   // media time of the current frame
    double frameDuration() const { return frameDur; }
    bool copyInto(FrameSlot& slot);   // snapshot of the current frame
#ifdef CORTE_D3D11
    GpuView* srvY() { return y.Get(); }
    GpuView* srvUV() { return uv.Get(); }
#else
    GpuView* srvY();
    GpuView* srvUV();
#endif
    float cropU = 1, cropV = 1;
    bool bt601 = false, fullRange = false, hardware = false;
    int dispW = 0, dispH = 0;
    double lastUse = 0;
    int framesDecoded = 0, seeks = 0;
#ifndef CORTE_D3D11
    struct FF;             // FFmpeg state (media_ff.cpp)
#endif

private:
    Gpu* gpu = nullptr;
    double cur = -1, curDur = 0, frameDur = 1.0 / 30;
    bool eos = false, have = false;
    double seekTarget = -1;   // >= 0 while decoding forward from a keyframe toward this time
#ifdef CORTE_D3D11
    IMFSourceReader* rd = nullptr;
    ComPtr<ID3D11Texture2D> nv12, swY, swUV;
    ComPtr<ID3D11ShaderResourceView> y, uv;
    UINT texW = 0, texH = 0;
    int codedW = 0, codedH = 0;
    long stride = 0;
    double tsOffset = 0;   // first frame timestamp (ignored MP4 edit list)
    bool loggedFmt = false;
    void readType();
    bool isOpen() const { return rd != nullptr; }
#else
    std::shared_ptr<FF> ff;
    ViewRef y, uv;
    void upload();
    bool isOpen() const { return ff != nullptr; }
#endif
    int readOne();   // 1 = got frame, 0 = nothing yet, -1 = end/error
    void seek(double t);
};

class MediaStore;

// Makes the timeline filmstrips, one media at a time: a worker thread decodes the next frame, then the UI
// thread (which owns the GPU drawing) shrinks it into a small tile.
class FilmstripMaker {
public:
    static constexpr int kTileW = 128, kTileH = 72;
    void init(Gpu& g, MediaStore& s) { gpu = &g; store = &s; }
    void update(const std::vector<int>& mediaIds, double budgetSec);   // UI thread, once per frame
    void shutdown();
    bool working() const { return cur != 0; }

private:
    Gpu* gpu = nullptr;
    MediaStore* store = nullptr;
    int cur = 0;   // media being done
    std::unique_ptr<VideoDecoder> dec;
    std::future<bool> job;
    void startJob(Media& m, double t);
};

// Turns blocks of decoded audio (any rate, any channel count, float) into the 48 kHz stereo disk cache plus
// the waveform peaks. Shared by both backends' audio decoders.
class AudioSink {
public:
    AudioSink(int rate, int channels, int mediaId);
    bool ok() const { return w.ok(); }
    void silence(double seconds);                    // stream that starts late
    void feed(const float* interleaved, size_t frames);
    bool finish(Media& m, double t0);                // flushes, maps the cache, fills m.pcm / m.peaks

private:
    AudioCacheWriter w;
    int rate, ch;
    std::vector<float> in;   // stereo frames waiting to be resampled; in[0] is frame `base` of the stream
    size_t base = 0, outIdx = 0, inTotal = 0;
    double step;
    std::vector<float> peaks;
    float peak = 0;
    int inPeak = 0;
    void emit(float l, float r);
    void produce(bool last);
};

// Backend: reads a media file's streams/size/duration (not images), and decodes its audio on a thread.
bool probeMedia(const std::wstring& path, Media& m, std::string& err);
void decodeAudioThread(Media* m, std::atomic<bool>* quit);

class MediaStore {
public:
    std::vector<std::unique_ptr<Media>> items;
    int nextId = 1;
    bool init(Gpu& g, std::string& err);    // backend
    void shutdown();                        // backend
    Media* import(const std::wstring& path, std::string& err, int forceId = 0);
    Media* get(int id);
    void remove(int id);
    bool busy() const;   // background audio decode running
    IMFDXGIDeviceManager* manager() const { return mgr; }
    Gpu* gpu = nullptr;

private:
    IMFDXGIDeviceManager* mgr = nullptr;
    unsigned token = 0;
    std::vector<std::thread> workers;
    std::atomic<bool> quit{false};
    bool makeThumb(Media& m);
    void stopWorkers();
};
