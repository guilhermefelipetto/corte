// Media backend on FFmpeg (GL build): video decoding (hardware when available), probing, audio decoding.
// Decoding runs on whatever thread calls frameAt(); the picture is uploaded to GL textures only when the UI
// thread asks for it (srvY/srvUV), since GL calls must stay on the context's thread.
#include "../media.h"
#include "gl.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

void glUpload(ViewRef& v, int w, int h, PixFmt f, const void* data, int pitch);   // gpu_gl.cpp

static std::string avErr(int e) {
    char b[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, b, sizeof b);
    return b;
}

// NV12 or YUV420P frame -> Y (R8) + interleaved UV (RG8) textures
static void uploadFrame(const AVFrame* f, ViewRef& y, ViewRef& uv) {
    int w = f->width, h = f->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
    glUpload(y, w, h, PixFmt::R8, f->data[0], f->linesize[0]);
    if (f->format == AV_PIX_FMT_NV12) {
        glUpload(uv, cw, ch, PixFmt::RG8, f->data[1], f->linesize[1] / 2);
    } else {   // planar U + V: interleave
        static thread_local std::vector<uint8_t> tmp;
        tmp.resize((size_t)cw * ch * 2);
        for (int yy = 0; yy < ch; yy++) {
            const uint8_t* u = f->data[1] + (size_t)yy * f->linesize[1];
            const uint8_t* v = f->data[2] + (size_t)yy * f->linesize[2];
            uint8_t* d = tmp.data() + (size_t)yy * cw * 2;
            for (int xx = 0; xx < cw; xx++) { d[xx * 2] = u[xx]; d[xx * 2 + 1] = v[xx]; }
        }
        glUpload(uv, cw, ch, PixFmt::RG8, tmp.data(), 0);
    }
}

struct VideoDecoder::FF {
    AVFormatContext* fmt = nullptr;
    AVCodecContext* cc = nullptr;
    AVBufferRef* hwdev = nullptr;
    AVPixelFormat hwfmt = AV_PIX_FMT_NONE;
    int si = -1;
    double tb = 0, startTime = 0;
    AVPacket* pkt = nullptr;
    AVFrame* frm = nullptr;    // decoder output
    AVFrame* sw = nullptr;     // hw -> system memory
    SwsContext* sws = nullptr; // anything that is not NV12 / YUV420P
    bool drained = false;
    std::mutex m;
    AVFrame* ready = nullptr;  // latest picture (NV12 or YUV420P), waiting to be uploaded
    bool dirty = false;
    ~FF() {
        av_frame_free(&ready);
        av_frame_free(&sw);
        av_frame_free(&frm);
        av_packet_free(&pkt);
        sws_freeContext(sws);
        avcodec_free_context(&cc);
        av_buffer_unref(&hwdev);
        avformat_close_input(&fmt);
    }
};

// One hardware device for every decoder: creating it costs ~50-150 ms, too much for each decoder open.
static AVBufferRef* sharedHwDevice(AVHWDeviceType t) {
    static std::mutex m;
    static AVBufferRef* dev[16] = {};
    static bool tried[16] = {};
    std::lock_guard<std::mutex> l(m);
    int i = (int)t & 15;
    if (!tried[i]) {
        tried[i] = true;
        if (av_hwdevice_ctx_create(&dev[i], t, nullptr, nullptr, 0) >= 0) logf("decodificacao por hardware: %s", av_hwdevice_get_type_name(t));
    }
    return dev[i] ? av_buffer_ref(dev[i]) : nullptr;
}

static AVPixelFormat pickHw(AVCodecContext* cc, const AVPixelFormat* fmts) {
    AVPixelFormat want = *(AVPixelFormat*)cc->opaque;
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; p++)
        if (*p == want) return *p;
    return fmts[0];   // hardware path refused: software
}

// Closing a hardware (CUDA) decoder takes 40-100 ms: the FFmpeg side is freed on a worker so the UI never waits
// for it. (The GL textures stay here: they are this object's members and go away on this thread.)
static std::mutex gReapM;
static std::vector<std::future<void>> gReaping;

static void reap(std::shared_ptr<VideoDecoder::FF> f) {
    std::lock_guard<std::mutex> l(gReapM);
    gReaping.erase(std::remove_if(gReaping.begin(), gReaping.end(),
                                  [](std::future<void>& x) { return x.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }),
                   gReaping.end());
    gReaping.push_back(std::async(std::launch::async, [f]() mutable { f.reset(); }));
}

void waitDecodersClosed() {
    std::lock_guard<std::mutex> l(gReapM);
    for (auto& x : gReaping) x.wait();
    gReaping.clear();
}

VideoDecoder::~VideoDecoder() {
    if (ff) reap(std::move(ff));
}

bool VideoDecoder::open(Gpu& g, IMFDXGIDeviceManager*, const std::wstring& path, std::string& err) {
    gpu = &g;
    for (int attempt = 0; attempt < 2; attempt++) {
        bool tryHw = attempt == 0 && !getenv("CORTE_SWDECODE");
        auto f = std::make_shared<FF>();
        if (avformat_open_input(&f->fmt, narrow(path).c_str(), nullptr, nullptr) < 0) { err = "não abriu o arquivo"; return false; }
        if (avformat_find_stream_info(f->fmt, nullptr) < 0) { err = "arquivo sem informações de stream"; return false; }
        const AVCodec* codec = nullptr;
        f->si = av_find_best_stream(f->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        if (f->si < 0 || !codec) { err = "sem vídeo"; return false; }
        AVStream* st = f->fmt->streams[f->si];
        f->tb = av_q2d(st->time_base);
        for (int i = 0; i < (int)f->fmt->nb_streams; i++)
            if (i != f->si) f->fmt->streams[i]->discard = AVDISCARD_ALL;
        f->cc = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(f->cc, st->codecpar);
        f->cc->pkt_timebase = st->time_base;
        if (tryHw) {
            // CUDA (NVIDIA), VA-API (Intel/AMD on Linux), D3D11VA (the Windows test build)
            const AVHWDeviceType types[] = {AV_HWDEVICE_TYPE_CUDA, AV_HWDEVICE_TYPE_VAAPI, AV_HWDEVICE_TYPE_D3D11VA};
            for (AVHWDeviceType t : types) {
                for (int i = 0;; i++) {
                    const AVCodecHWConfig* hc = avcodec_get_hw_config(codec, i);
                    if (!hc) break;
                    if (hc->device_type == t && (hc->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                        (f->hwdev = sharedHwDevice(t)) != nullptr) {
                        f->hwfmt = hc->pix_fmt;
                        break;
                    }
                }
                if (f->hwdev) break;
            }
            if (!f->hwdev) tryHw = false;
        }
        if (f->hwdev) {
            f->cc->hw_device_ctx = av_buffer_ref(f->hwdev);
            f->cc->opaque = &f->hwfmt;
            f->cc->get_format = pickHw;
            f->cc->thread_count = 1;
        } else {
            f->cc->thread_count = 0;   // all cores
            f->cc->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;
        }
        if (avcodec_open2(f->cc, codec, nullptr) < 0) { err = "decoder não abriu"; if (tryHw) continue; return false; }
        f->pkt = av_packet_alloc();
        f->frm = av_frame_alloc();
        f->sw = av_frame_alloc();
        f->ready = av_frame_alloc();
        AVRational fr = st->avg_frame_rate.num ? st->avg_frame_rate : st->r_frame_rate;
        if (fr.num > 0 && fr.den > 0) frameDur = av_q2d(av_inv_q(fr));
        ff = std::move(f);
        hardware = tryHw;
        have = false; eos = false; cur = -1;
        // prime the first frame so we know whether this path really works
        int r = 0, guard = 0;
        while ((r = readOne()) == 0 && guard++ < 256) {}
        if (r == 1 && have) {
            // like the Media Foundation path: the first frame is media time 0
            if (cur > 0 && cur < 0.5) { ff->startTime = cur; cur = 0; }
            if (ff->startTime > 0) logf("decoder: compensando atraso de %.1f ms no inicio", ff->startTime * 1000);
            err.clear();
            return true;
        }
        err = "nenhum frame decodificado";
        ff.reset();
    }
    return false;
}

int VideoDecoder::readOne() {
    FF& f = *ff;
    for (;;) {
        int r = avcodec_receive_frame(f.cc, f.frm);
        if (r == 0) break;
        if (r == AVERROR_EOF) { eos = true; return -1; }
        if (r != AVERROR(EAGAIN)) { eos = true; return -1; }
        if (f.drained) { eos = true; return -1; }
        // needs input
        for (;;) {
            int rr = av_read_frame(f.fmt, f.pkt);
            if (rr < 0) {   // end of file: flush the decoder
                avcodec_send_packet(f.cc, nullptr);
                f.drained = true;
                break;
            }
            if (f.pkt->stream_index != f.si) { av_packet_unref(f.pkt); continue; }
            avcodec_send_packet(f.cc, f.pkt);
            av_packet_unref(f.pkt);
            break;
        }
    }
    AVFrame* pic = f.frm;
    if (f.frm->format == f.hwfmt && f.hwdev) {
        av_frame_unref(f.sw);
        if (av_hwframe_transfer_data(f.sw, f.frm, 0) < 0) { av_frame_unref(f.frm); return 0; }
        av_frame_copy_props(f.sw, f.frm);
        pic = f.sw;
    }
    AVFrame* out = av_frame_alloc();
    if (pic->format == AV_PIX_FMT_NV12 || pic->format == AV_PIX_FMT_YUV420P || pic->format == AV_PIX_FMT_YUVJ420P) {
        av_frame_ref(out, pic);
    } else {   // 10-bit, 4:2:2, RGB...: convert to NV12
        out->format = AV_PIX_FMT_NV12; out->width = pic->width; out->height = pic->height;
        av_frame_get_buffer(out, 0);
        f.sws = sws_getCachedContext(f.sws, pic->width, pic->height, (AVPixelFormat)pic->format, pic->width, pic->height,
                                     AV_PIX_FMT_NV12, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (f.sws) sws_scale(f.sws, pic->data, pic->linesize, 0, pic->height, out->data, out->linesize);
        av_frame_copy_props(out, pic);
    }
    int64_t ts = pic->best_effort_timestamp != AV_NOPTS_VALUE ? pic->best_effort_timestamp : pic->pts;
    double t = ts != AV_NOPTS_VALUE ? ts * f.tb : (have ? cur + curDur : 0);
    double d = pic->duration > 0 ? pic->duration * f.tb : frameDur;
    bt601 = pic->colorspace == AVCOL_SPC_BT470BG || pic->colorspace == AVCOL_SPC_SMPTE170M ||
            (pic->colorspace == AVCOL_SPC_UNSPECIFIED && pic->height > 0 && pic->height < 720);
    fullRange = pic->color_range == AVCOL_RANGE_JPEG || pic->format == AV_PIX_FMT_YUVJ420P;
    dispW = pic->width; dispH = pic->height;
    cropU = cropV = 1;
    av_frame_unref(f.frm);
    {
        std::lock_guard<std::mutex> l(f.m);
        av_frame_unref(f.ready);
        av_frame_move_ref(f.ready, out);
        f.dirty = true;
    }
    av_frame_free(&out);
    cur = t - f.startTime;
    curDur = d;
    have = true;
    framesDecoded++;
    return 1;
}

void VideoDecoder::seek(double t) {
    FF& f = *ff;
    int64_t ts = (int64_t)((std::max(0.0, t) + f.startTime) / f.tb);
    av_seek_frame(f.fmt, f.si, ts, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(f.cc);
    f.drained = false;
    eos = false;
    seeks++;
}

void VideoDecoder::upload() {
    if (!ff || !glThreadOK()) return;
    std::lock_guard<std::mutex> l(ff->m);
    if (!ff->dirty || !ff->ready->data[0]) return;
    uploadFrame(ff->ready, y, uv);
    ff->dirty = false;
}

GpuView* VideoDecoder::srvY() { upload(); return raw(y); }
GpuView* VideoDecoder::srvUV() { upload(); return raw(uv); }

bool VideoDecoder::copyInto(FrameSlot& s) {
    if (!ff) return false;
    std::lock_guard<std::mutex> l(ff->m);
    if (!ff->ready->data[0]) return false;
    AVFrame* c = av_frame_clone(ff->ready);   // shares the buffers: no copy
    if (!c) return false;
    s.frame = std::shared_ptr<void>(c, [](void* p) { AVFrame* fr = (AVFrame*)p; av_frame_free(&fr); });
    s.dirty = true;
    s.gpu = gpu;
    s.t = position();
    s.bytes = (size_t)c->width * c->height * 3 / 2;
    return true;
}

GpuView* FrameSlot::viewY() {
    if (dirty && frame && glThreadOK()) { uploadFrame((const AVFrame*)frame.get(), y, uv); dirty = false; }
    return raw(y);
}

GpuView* FrameSlot::viewUV() {
    viewY();
    return raw(uv);
}

// ---------------------------------------------------------------- store

bool MediaStore::init(Gpu& g, std::string&) {
    gpu = &g;
    av_log_set_level(getenv("CORTE_FFLOG") ? AV_LOG_INFO : AV_LOG_ERROR);
    logf("FFmpeg %s (libavcodec %d.%d)", av_version_info(), LIBAVCODEC_VERSION_MAJOR, LIBAVCODEC_VERSION_MINOR);
    return true;
}

void MediaStore::shutdown() {
    stopWorkers();
    waitDecodersClosed();
}

bool probeMedia(const std::wstring& path, Media& m, std::string& err) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, narrow(path).c_str(), nullptr, nullptr) < 0) { err = "formato não reconhecido"; return false; }
    if (avformat_find_stream_info(fmt, nullptr) < 0) { avformat_close_input(&fmt); err = "arquivo sem streams"; return false; }
    if (fmt->duration > 0) m.duration = fmt->duration / (double)AV_TIME_BASE;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        AVStream* st = fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) && !m.hasVideo) {
            // (cover art in audio files is an "attached picture" stream: ignored)
            m.hasVideo = true;
            m.width = st->codecpar->width;
            m.height = st->codecpar->height;
            AVRational fr = st->avg_frame_rate.num ? st->avg_frame_rate : st->r_frame_rate;
            if (fr.num > 0 && fr.den > 0) m.fps = av_q2d(fr);
            if (st->duration > 0 && m.duration <= 0) m.duration = st->duration * av_q2d(st->time_base);
        }
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) m.hasAudio = true;
    }
    avformat_close_input(&fmt);
    if (!m.hasVideo && !m.hasAudio) { err = "sem trilhas de vídeo ou áudio"; return false; }
    m.kind = m.hasVideo ? MediaKind::Video : MediaKind::Audio;
    if (m.hasVideo && m.fps <= 0) m.fps = 30;
    return true;
}

// The first audio stream, converted by libswresample to 48 kHz stereo float, straight into the disk cache.
void decodeAudioThread(Media* m, std::atomic<bool>* quit) {
    double t0 = nowSec();
    auto fail = [&](const std::string& why) {
        logf("audio %s: %s", m->name.c_str(), why.c_str());
        m->audioState.store(-1);
    };
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, narrow(m->path).c_str(), nullptr, nullptr) < 0) return fail("abrir");
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> fmtGuard(fmt, [](AVFormatContext* p) { avformat_close_input(&p); });
    if (avformat_find_stream_info(fmt, nullptr) < 0) return fail("streams");
    const AVCodec* codec = nullptr;
    int si = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (si < 0 || !codec) return fail("sem audio");
    for (int i = 0; i < (int)fmt->nb_streams; i++)
        if (i != si) fmt->streams[i]->discard = AVDISCARD_ALL;
    AVStream* st = fmt->streams[si];
    AVCodecContext* cc = avcodec_alloc_context3(codec);
    std::unique_ptr<AVCodecContext, void (*)(AVCodecContext*)> ccGuard(cc, [](AVCodecContext* p) { avcodec_free_context(&p); });
    avcodec_parameters_to_context(cc, st->codecpar);
    cc->pkt_timebase = st->time_base;
    if (avcodec_open2(cc, codec, nullptr) < 0) return fail("decoder");
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    SwrContext* swr = nullptr;
    if (cc->ch_layout.nb_channels == 0) av_channel_layout_default(&cc->ch_layout, 2);
    if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_FLT, kRate, &cc->ch_layout, cc->sample_fmt, cc->sample_rate, 0, nullptr) < 0 ||
        swr_init(swr) < 0) {
        swr_free(&swr);
        return fail("conversor de audio");
    }
    std::unique_ptr<SwrContext, void (*)(SwrContext*)> swrGuard(swr, [](SwrContext* p) { swr_free(&p); });
    AudioSink sink(kRate, 2, m->id);
    if (!sink.ok()) return fail("arquivo temporario");
    AVPacket* pkt = av_packet_alloc();
    AVFrame* fr = av_frame_alloc();
    std::vector<float> buf;
    bool first = true;
    double fileStart = fmt->start_time != AV_NOPTS_VALUE ? fmt->start_time / (double)AV_TIME_BASE : 0;
    auto drain = [&]() {
        while (avcodec_receive_frame(cc, fr) >= 0) {
            if (first) {
                first = false;
                int64_t ts = fr->best_effort_timestamp != AV_NOPTS_VALUE ? fr->best_effort_timestamp : fr->pts;
                double at = ts != AV_NOPTS_VALUE ? ts * av_q2d(st->time_base) - fileStart : 0;
                if (at > 0.0005) sink.silence(at);   // stream starting late: keep it in sync
            }
            int maxOut = swr_get_out_samples(swr, fr->nb_samples);
            buf.resize((size_t)std::max(0, maxOut) * 2 + 64);
            uint8_t* o[1] = {(uint8_t*)buf.data()};
            int n = swr_convert(swr, o, maxOut, (const uint8_t**)fr->extended_data, fr->nb_samples);
            if (n > 0) sink.feed(buf.data(), (size_t)n);
            av_frame_unref(fr);
        }
    };
    while (!quit->load() && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == si && avcodec_send_packet(cc, pkt) >= 0) drain();
        av_packet_unref(pkt);
    }
    avcodec_send_packet(cc, nullptr);
    drain();
    {   // what the resampler still holds
        buf.resize(8192 * 2);
        uint8_t* o[1] = {(uint8_t*)buf.data()};
        int n = swr_convert(swr, o, 8192, nullptr, 0);
        if (n > 0) sink.feed(buf.data(), (size_t)n);
    }
    av_frame_free(&fr);
    av_packet_free(&pkt);
    if (quit->load()) return fail("cancelado");
    if (!sink.finish(*m, t0)) fail("escrever o cache de audio");
}
