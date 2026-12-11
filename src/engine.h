#pragma once
#include "project.h"
#include <future>

// Turns a Project + time into pixels (GPU composite) and samples (audio mix).
//
// Decoders are pooled per media, not per clip: when a recording is split into pieces, the piece that
// comes next reuses the decoder that is already positioned right there, so cuts play without a hitch.
// During playback, clips coming up soon get a decoder opened and pre-seeked on a worker thread.
class Engine {
public:
    RenderTarget comp;   // project-sized BGRA composite
    ~Engine() { reset(); }
    void init(Gpu& g, MediaStore& s) { gpu = &g; store = &s; }
    // Composites time t. Returns true when every layer shows its exact frame.
    // interactive = paused preview (scrub, stepping, editing): never blocks on a seek. A decoder that needs
    // to seek does it on a worker thread while this keeps compositing the nearest frame reached so far;
    // the caller renders again next frame (returns false) until it is exact. Non-interactive (playback,
    // export) decodes synchronously and stops any running worker first.
    // proxy: use a media's proxy (when ready) instead of the original; preview only, never export
    bool render(const Project& p, double t, bool interactive = false, bool proxy = false);
    // Mixes `frames` stereo frames starting at timeline time t0 into out (2*frames floats).
    // Clips with speed != 1 and keepPitch use a time-stretched copy of their audio made in the background;
    // until it is ready they play resampled (pitch shifted). wait = block until it is ready (export).
    void mix(const Project& p, double t0, int frames, float* out, bool wait = false);
    void warmAudio(const Project& p);   // starts the time-stretch of every clip that needs one
    void prefetch(const Project& p, double t, double ahead, bool proxy = false);
    void collect(const Project& p);   // frees idle decoders
    void reset();
    size_t decoderCount() const { return pool.size(); }
    IMFDXGIDeviceManager* dxgiManager() const { return store ? store->manager() : nullptr; }
    int opensSync = 0, opensAsync = 0, seeksAsync = 0;

    // Background seek for one pooled decoder. While `running`, only the worker touches the decoder;
    // the UI thread just retargets it (under `m`) and draws whatever frame it holds.
    struct Job {
        std::mutex m;
        double target = 0;
        bool running = false, stop = false;
        std::future<void> fut;
    };

    // Time-stretched audio of a media range [a, b) at one speed (same pitch).
    struct Stretch {
        int mediaId = 0, speedMilli = 1000;
        double a = 0, b = 0;
        std::unique_ptr<AudioCache> pcm;   // stereo int16 on disk, (b - a) / speed seconds
        std::atomic<bool> ready{false};
        std::future<void> fut;
    };
    const Stretch* stretchFor(const Media& m, const Clip& c, bool wait);
    int stretchesMade = 0;

    // Backwards playback: decoding each frame backwards would mean a seek + a GOP of decoding per frame.
    // Instead a chunk of kRevChunk frames is decoded forwards once into owned textures and shown in reverse.
    static constexpr int kRevChunk = 24;
    struct RevChunk {
        std::vector<FrameSlot> frames;
        int count = 0;
    };
    // Two chunks: the one on screen and the one before it, decoded on a worker while this one plays.
    struct RevSource {
        int mediaId = 0;
        std::unique_ptr<VideoDecoder> d;
        RevChunk cur, next;
        std::future<void> job;   // filling `next`; while valid only the worker touches d and next
        unsigned usedFrame = 0;
        double lastUse = 0;
        ~RevSource() { if (job.valid()) job.wait(); }
    };
    std::atomic<int> revFills{0};
    int revWaits = 0;   // times playback had to wait for the background chunk
    size_t reverseBytes() const {
        size_t b = 0;
        for (auto& r : revs)
            for (auto* ch : {&r->cur, &r->next})
                for (auto& f : ch->frames) b += f.bytes;
        return b;
    }

private:
    std::vector<std::unique_ptr<RevSource>> revs;
    FrameSlot* reverseFrame(const Media& m, double t, RevSource** out);
    void fillChunk(RevSource& rs, RevChunk& ch, double x);
    std::vector<std::shared_ptr<Stretch>> stretches;
    struct Pooled {
        std::unique_ptr<VideoDecoder> d;
        int mediaId = 0;
        bool proxy = false;
        unsigned usedFrame = 0;
        std::shared_ptr<Job> job = std::make_shared<Job>();
        bool busy() const { std::lock_guard<std::mutex> l(job->m); return job->running; }
    };
    struct Pending {
        int mediaId;
        bool proxy;
        double at;
        std::future<std::unique_ptr<VideoDecoder>> fut;
    };
    Gpu* gpu = nullptr;
    MediaStore* store = nullptr;
    std::vector<Pooled> pool;
    std::vector<Pending> pending;
    std::unordered_map<int, bool> failed;   // media ids that can't be decoded
    unsigned frameNo = 0;
    bool curProxy = false;   // decoders picked right now are for the proxy file
    void harvest();
    void quiesce();   // stops and waits for all background seeks
    Pooled* pick(const Media& m, double t, bool interactive);
    VideoDecoder* acquire(const Media& m, double t);
    VideoDecoder* acquireInteractive(const Media& m, double t, bool& exact);
};
