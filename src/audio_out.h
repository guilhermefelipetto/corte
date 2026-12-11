#pragma once
#include "common.h"

struct IXAudio2;
struct IXAudio2MasteringVoice;
struct IXAudio2SourceVoice;

// Streams stereo float @ 48 kHz to the default device: XAudio2 (D3D11 build) or SDL audio (GL build).
class AudioOut {
public:
    static constexpr int kChunk = 1024;   // ~21 ms
    static constexpr int kBuffers = 8;
    bool init();
    void shutdown();
    void start();
    void stop();
    int queued();
    void submit(const float* stereo);   // kChunk frames
#ifdef CORTE_D3D11
    bool ok() const { return src != nullptr; }

private:
    IXAudio2* xa = nullptr;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* src = nullptr;
    std::vector<float> bufs[kBuffers];
    int next = 0;
#else
    bool ok() const { return dev != 0; }

private:
    unsigned dev = 0;   // SDL_AudioDeviceID
#endif
    bool running = false;
};
