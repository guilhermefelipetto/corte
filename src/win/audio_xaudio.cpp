#include "../audio_out.h"
#include <xaudio2.h>

bool AudioOut::init() {
    if (FAILED(XAudio2Create(&xa, 0, XAUDIO2_DEFAULT_PROCESSOR))) { xa = nullptr; return false; }
    if (FAILED(xa->CreateMasteringVoice(&master, 2, 48000))) { logf("XAudio2: sem dispositivo de saida"); return false; }
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wf.nChannels = 2;
    wf.nSamplesPerSec = 48000;
    wf.wBitsPerSample = 32;
    wf.nBlockAlign = 8;
    wf.nAvgBytesPerSec = 48000 * 8;
    if (FAILED(xa->CreateSourceVoice(&src, &wf))) { src = nullptr; return false; }
    for (auto& b : bufs) b.resize(kChunk * 2);
    return true;
}

void AudioOut::shutdown() {
    if (src) { src->DestroyVoice(); src = nullptr; }
    if (master) { master->DestroyVoice(); master = nullptr; }
    if (xa) { xa->Release(); xa = nullptr; }
}

void AudioOut::start() {
    if (!src) return;
    stop();
    src->Start(0);
    running = true;
}

void AudioOut::stop() {
    if (!src) return;
    src->Stop(0);
    src->FlushSourceBuffers();
    running = false;
}

int AudioOut::queued() {
    if (!src) return kBuffers;
    XAUDIO2_VOICE_STATE st;
    src->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
    return (int)st.BuffersQueued;
}

void AudioOut::submit(const float* stereo) {
    if (!src) return;
    auto& b = bufs[next];
    next = (next + 1) % kBuffers;
    memcpy(b.data(), stereo, kChunk * 2 * sizeof(float));
    XAUDIO2_BUFFER xb{};
    xb.AudioBytes = kChunk * 2 * sizeof(float);
    xb.pAudioData = (const BYTE*)b.data();
    src->SubmitSourceBuffer(&xb);
}
