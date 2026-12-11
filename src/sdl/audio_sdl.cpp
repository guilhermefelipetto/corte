// AudioOut on SDL2's queued audio (GL build).
#include "../audio_out.h"
#include "gl.h"

bool AudioOut::init() {
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        logf("SDL audio: %s", SDL_GetError());
        return false;
    }
    SDL_AudioSpec want{}, have{};
    want.freq = 48000;
    want.format = AUDIO_F32SYS;
    want.channels = 2;
    want.samples = kChunk;
    dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (!dev) { logf("SDL audio: sem dispositivo de saida (%s)", SDL_GetError()); return false; }
    return true;
}

void AudioOut::shutdown() {
    if (dev) SDL_CloseAudioDevice(dev);
    dev = 0;
}

void AudioOut::start() {
    if (!dev) return;
    stop();
    SDL_PauseAudioDevice(dev, 0);
    running = true;
}

void AudioOut::stop() {
    if (!dev) return;
    SDL_PauseAudioDevice(dev, 1);
    SDL_ClearQueuedAudio(dev);
    running = false;
}

int AudioOut::queued() {
    if (!dev) return kBuffers;
    return (int)(SDL_GetQueuedAudioSize(dev) / (kChunk * 2 * sizeof(float)));
}

void AudioOut::submit(const float* stereo) {
    if (dev) SDL_QueueAudio(dev, stereo, kChunk * 2 * sizeof(float));
}
