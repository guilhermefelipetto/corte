// Exporter on FFmpeg (GL build). Same flow as win/exporter_mf.cpp: composite -> NV12 on the GPU -> read back
// -> H.264 + AAC in MP4. Encoder: h264_nvenc (NVIDIA) in constant-quality mode with a bitrate ceiling, else
// libx264 (CRF), else whatever H.264 encoder this FFmpeg has.
#include "../exporter.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
}

struct Exporter::FF {
    AVFormatContext* oc = nullptr;
    AVCodecContext* vc = nullptr;
    AVCodecContext* ac = nullptr;
    AVStream* vs = nullptr;
    AVStream* as = nullptr;
    AVFrame* vf = nullptr;
    AVFrame* af = nullptr;
    AVPacket* pkt = nullptr;
    std::vector<float> pending;   // interleaved stereo waiting for a full AAC frame
    int64_t audioPts = 0;
    std::string encoder;
    bool headerWritten = false;
    ~FF() {
        av_frame_free(&vf);
        av_frame_free(&af);
        av_packet_free(&pkt);
        avcodec_free_context(&vc);
        avcodec_free_context(&ac);
        if (oc) {
            if (oc->pb) avio_closep(&oc->pb);
            avformat_free_context(oc);
        }
    }
};

static std::string avErr(int e) {
    char b[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, b, sizeof b);
    return b;
}

Exporter::~Exporter() {
    if (finalizeJob.valid()) finalizeJob.wait();
    if (closing.valid()) closing.wait();
    ff.reset();
}

// Drops the encoder; closing it can take long (NVENC), so that happens on a worker.
void Exporter::release() {
    if (!ff) return;
    if (closing.valid()) closing.wait();
    std::shared_ptr<FF> f = std::move(ff);
    closing = std::async(std::launch::async, [f]() mutable { f.reset(); });
}

// Sends one frame (or the flush with null) and writes whatever packets come out.
static int encodeWrite(AVFormatContext* oc, AVCodecContext* c, AVStream* st, AVFrame* f, AVPacket* pkt) {
    int r = avcodec_send_frame(c, f);
    if (r < 0 && r != AVERROR_EOF) return r;
    for (;;) {
        r = avcodec_receive_packet(c, pkt);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return 0;
        if (r < 0) return r;
        av_packet_rescale_ts(pkt, c->time_base, st->time_base);
        pkt->stream_index = st->index;
        r = av_interleaved_write_frame(oc, pkt);
        if (r < 0) return r;
    }
}

bool Exporter::begin(Gpu& g, Engine& e, const Project& p, const std::wstring& outPath, std::string& err, double rangeEnd) {
    release();
    gpu = &g; eng = &e; proj = p; path = outPath;
    if (finalizeJob.valid()) finalizeJob.wait();
    if (closing.valid()) closing.wait();   // the file of a cancelled run must be closed before reusing its name
    active = failed = done = finalizing = false;
    frame = 0; audioWritten = 0;
    tDecode = tReadback = tCopy = tWrite = tAudio = 0; error.clear();
    if (proj.width % 2) proj.width--;
    if (proj.height % 2) proj.height--;
    double dur = rangeEnd > 0 ? rangeEnd : proj.duration();
    total = sampleTimes.empty() ? (int)std::ceil(dur * proj.fps - 1e-6) : (int)sampleTimes.size();
    if (total <= 0) { err = "timeline vazia"; return false; }
    const int W = proj.width, H = proj.height;
    int num = (int)std::llround(proj.fps * 1000), den = 1000;
    AVRational rate = av_make_q(num, den);
    av_reduce(&rate.num, &rate.den, num, den, 1 << 30);
    kbps = clampv((int)((double)W * H * proj.fps * 0.16 / 1000.0), 2000, 120000);
    capKbps = kbps * 3 / 2;
    guardLogs = 0;
    avgMbps = 0;
    qualityMode = getenv("CORTE_CBR") == nullptr;
    quality = qualityMin = qualityTarget;
    gpuInput = false;

    ff = std::make_shared<FF>();
    FF& f = *ff;
    std::string file = narrow(path);
    if (avformat_alloc_output_context2(&f.oc, nullptr, "mp4", file.c_str()) < 0 || !f.oc) { err = "muxer MP4 indisponivel"; release(); return false; }

    // constant quality: the D3D11 build's quality 80 matches ~cq 23 (NVENC) / crf 20 (x264) on gameplay
    int cq = clampv((int)std::lround(51 - qualityTarget * 0.35), 0, 51);
    int crf = clampv((int)std::lround(51 - qualityTarget * 0.39), 0, 51);
    const char* names[] = {"h264_nvenc", "libx264", "libopenh264", nullptr};
    std::string tried;
    for (int i = 0; !f.vc && i < 4; i++) {
        const AVCodec* codec = names[i] ? avcodec_find_encoder_by_name(names[i]) : avcodec_find_encoder(AV_CODEC_ID_H264);
        if (!codec) continue;
        AVCodecContext* c = avcodec_alloc_context3(codec);
        c->width = W; c->height = H;
        c->time_base = av_inv_q(rate);
        c->framerate = rate;
        c->gop_size = gopFrames > 0 ? gopFrames : std::max(1, (int)std::lround(proj.fps));   // keyframe every second
        c->max_b_frames = 0;
        c->pix_fmt = AV_PIX_FMT_NV12;
        bool nv12ok = false;
        for (const AVPixelFormat* pf = codec->pix_fmts; pf && *pf != AV_PIX_FMT_NONE; pf++) if (*pf == AV_PIX_FMT_NV12) nv12ok = true;
        if (!nv12ok) c->pix_fmt = AV_PIX_FMT_YUV420P;
        c->color_primaries = AVCOL_PRI_BT709; c->color_trc = AVCOL_TRC_BT709; c->colorspace = AVCOL_SPC_BT709;
        c->color_range = AVCOL_RANGE_MPEG;
        if (f.oc->oformat->flags & AVFMT_GLOBALHEADER) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        std::string n = codec->name;
        if (qualityMode) {
            c->rc_max_rate = (int64_t)capKbps * 1000;
            c->rc_buffer_size = (int)std::min<int64_t>((int64_t)capKbps * 2000, INT32_MAX);
            if (n == "h264_nvenc") {
                av_opt_set(c->priv_data, "preset", "p1", 0);   // fastest, like QualityVsSpeed 0 on Windows
                av_opt_set(c->priv_data, "rc", "vbr", 0);
                av_opt_set_int(c->priv_data, "cq", cq, 0);
                c->bit_rate = 0;
            } else if (n == "libx264") {
                av_opt_set(c->priv_data, "preset", "veryfast", 0);
                av_opt_set_int(c->priv_data, "crf", crf, 0);
            } else {
                c->bit_rate = (int64_t)kbps * 1000;
            }
        } else {
            c->bit_rate = (int64_t)kbps * 1000;
            c->rc_max_rate = c->bit_rate;
            c->rc_buffer_size = (int)std::min<int64_t>(c->bit_rate * 2, INT32_MAX);
            if (n == "h264_nvenc") av_opt_set(c->priv_data, "preset", "p1", 0);
            if (n == "libx264") av_opt_set(c->priv_data, "preset", "veryfast", 0);
        }
        int r = avcodec_open2(c, codec, nullptr);
        if (r < 0) {
            tried += n + " (" + avErr(r) + ") ";
            avcodec_free_context(&c);
            continue;
        }
        f.vc = c;
        f.encoder = n;
    }
    if (!f.vc) { err = "nenhum encoder H.264 abriu: " + tried; release(); return false; }
    f.vs = avformat_new_stream(f.oc, nullptr);
    avcodec_parameters_from_context(f.vs->codecpar, f.vc);
    f.vs->time_base = f.vc->time_base;
    f.vs->avg_frame_rate = rate;

    if (sampleTimes.empty() && !noAudio) {
        const AVCodec* a = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (!a) { err = "encoder AAC indisponivel"; release(); return false; }
        f.ac = avcodec_alloc_context3(a);
        f.ac->sample_rate = kRate;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        av_channel_layout_copy(&f.ac->ch_layout, &stereo);
        f.ac->sample_fmt = AV_SAMPLE_FMT_FLTP;
        f.ac->bit_rate = 192000;
        f.ac->time_base = {1, kRate};
        if (f.oc->oformat->flags & AVFMT_GLOBALHEADER) f.ac->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if (avcodec_open2(f.ac, a, nullptr) < 0) { err = "AAC nao abriu"; release(); return false; }
        f.as = avformat_new_stream(f.oc, nullptr);
        avcodec_parameters_from_context(f.as->codecpar, f.ac);
        f.as->time_base = f.ac->time_base;
        f.af = av_frame_alloc();
        f.af->format = AV_SAMPLE_FMT_FLTP;
        f.af->nb_samples = f.ac->frame_size > 0 ? f.ac->frame_size : 1024;
        av_channel_layout_copy(&f.af->ch_layout, &stereo);
        f.af->sample_rate = kRate;
        av_frame_get_buffer(f.af, 0);
    }
    if (avio_open(&f.oc->pb, file.c_str(), AVIO_FLAG_WRITE) < 0) { err = "não consegui criar o arquivo"; release(); return false; }
    if (avformat_write_header(f.oc, nullptr) < 0) { err = "cabeçalho MP4 falhou"; release(); return false; }
    f.headerWritten = true;
    f.vf = av_frame_alloc();
    f.vf->format = f.vc->pix_fmt; f.vf->width = W; f.vf->height = H;
    av_frame_get_buffer(f.vf, 0);
    f.pkt = av_packet_alloc();
    // yRT / uvRT are made on the first frame: begin() may run on a worker thread, GL can't
    active = true;
    startedAt = nowSec();
    char rc[64];
    if (qualityMode) snprintf(rc, sizeof rc, "qualidade %d (teto %d kbps)", qualityTarget, capKbps);
    else snprintf(rc, sizeof rc, "%d kbps fixo", kbps);
    if (sampleTimes.empty())
        logf("export: %dx%d @ %.3f fps (%d/%d), %d frames, %s, encoder %s -> %s", W, H, proj.fps, rate.num, rate.den, total, rc,
             f.encoder.c_str(), file.c_str());
    return true;
}

bool Exporter::writeFrame(int i, bool rendered) {
    FF& f = *ff;
    const int W = proj.width, H = proj.height;
    double c0 = nowSec();
    if (!rendered) eng->render(proj, i / proj.fps);
    double c1 = nowSec();
    tDecode += c1 - c0;
    if (!yRT.valid() && (!yRT.ensure(*gpu, W, H, PixFmt::R8) || !uvRT.ensure(*gpu, W / 2, H / 2, PixFmt::RG8))) return false;
    gpu->toNV12(eng->comp, yRT, uvRT);
    if (!gpu->readPixels(yRT, yBuf) || !gpu->readPixels(uvRT, uvBuf)) return false;
    double c2 = nowSec();
    tReadback += c2 - c1;
    if (av_frame_make_writable(f.vf) < 0) return false;
    for (int y = 0; y < H; y++) memcpy(f.vf->data[0] + (size_t)y * f.vf->linesize[0], yBuf.data() + (size_t)y * W, W);
    const int cw = W / 2, ch = H / 2;
    if (f.vc->pix_fmt == AV_PIX_FMT_NV12) {
        for (int y = 0; y < ch; y++) memcpy(f.vf->data[1] + (size_t)y * f.vf->linesize[1], uvBuf.data() + (size_t)y * cw * 2, cw * 2);
    } else {   // planar
        for (int y = 0; y < ch; y++) {
            const uint8_t* s = uvBuf.data() + (size_t)y * cw * 2;
            uint8_t* u = f.vf->data[1] + (size_t)y * f.vf->linesize[1];
            uint8_t* v = f.vf->data[2] + (size_t)y * f.vf->linesize[2];
            for (int x = 0; x < cw; x++) { u[x] = s[x * 2]; v[x] = s[x * 2 + 1]; }
        }
    }
    f.vf->pts = i;
    double c3 = nowSec();
    tCopy += c3 - c2;
    if (encodeWrite(f.oc, f.vc, f.vs, f.vf, f.pkt) < 0) return false;
    double c4 = nowSec();
    tWrite += c4 - c3;
    bool ok = writeAudioUntil((i + 1) / proj.fps);
    tAudio += nowSec() - c4;
    return ok;
}

bool Exporter::writeAudioUntil(double t) {
    if (!sampleTimes.empty() || noAudio || !ff->ac) return true;
    FF& f = *ff;
    long long target = std::llround(t * kRate);
    while (audioWritten < target) {
        int n = (int)std::min<long long>(4800, target - audioWritten);
        mixBuf.resize((size_t)n * 2);
        eng->mix(proj, (double)audioWritten / kRate, n, mixBuf.data(), true);
        f.pending.insert(f.pending.end(), mixBuf.begin(), mixBuf.end());
        audioWritten += n;
    }
    const int fs = f.af->nb_samples;
    size_t used = 0;
    while (f.pending.size() - used >= (size_t)fs * 2) {
        if (av_frame_make_writable(f.af) < 0) return false;
        float* l = (float*)f.af->data[0];
        float* r = (float*)f.af->data[1];
        const float* s = f.pending.data() + used;
        for (int k = 0; k < fs; k++) { l[k] = s[k * 2]; r[k] = s[k * 2 + 1]; }
        f.af->pts = f.audioPts;
        f.audioPts += fs;
        used += (size_t)fs * 2;
        if (encodeWrite(f.oc, f.ac, f.as, f.af, f.pkt) < 0) return false;
    }
    f.pending.erase(f.pending.begin(), f.pending.begin() + used);
    return true;
}

bool Exporter::step(double budgetSec) {
    if (!active) return false;
    if (finalizing) {
        if (finalizeJob.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return true;
        int r = finalizeJob.get();
        finalizing = false;
        active = false;
        release();
        elapsed = nowSec() - startedAt;
        if (r < 0) {
            error = "finalizar o MP4 falhou: " + avErr(r);
            failed = true;
            return false;
        }
        done = true;
        long long fsz = plat::fileSize(path);
        if (fsz > 0) avgMbps = fsz * 8.0 / 1e6 / (total / proj.fps);
        if (sampleTimes.empty()) logf("export ok: %d frames em %.2f s (%.0f fps); finalizar levou %.0f ms; arquivo com %.1f Mbps", total, elapsed,
             total / std::max(1e-6, elapsed), (nowSec() - sentAt) * 1000, avgMbps);
        logf("  por frame: decode+composicao %.2f ms, GPU->CPU %.2f ms, copia %.2f ms, encoder %.2f ms, audio %.2f ms",
             tDecode / total * 1000, tReadback / total * 1000, tCopy / total * 1000, tWrite / total * 1000,
             tAudio / total * 1000);
        return false;
    }
    double t0 = nowSec();
    while (frame < total) {
        // Size estimate: jumping to the next sample can need a long seek; render like the paused preview
        // does (seeks on a worker) and come back next UI frame.
        bool sampling = !sampleTimes.empty();
        if (sampling && !eng->render(proj, sampleTimes[frame], true)) break;
        if (!writeFrame(frame, sampling)) {
            error = "falha ao codificar o frame " + std::to_string(frame);
            failed = true; active = false;
            release();
            plat::removeFile(path);
            return false;
        }
        frame++;
        if (nowSec() - t0 > budgetSec) break;
    }
    elapsed = nowSec() - startedAt;
    if (frame >= total) {
        // last partial AAC frame (padded with silence), encoder flush and the MP4 index, off the UI thread
        FF* fp = ff.get();
        if (fp->ac && !fp->pending.empty()) {
            fp->pending.resize((size_t)fp->af->nb_samples * 2, 0.f);
            writeAudioUntil(audioWritten / (double)kRate);
        }
        finalizing = true;
        sentAt = nowSec();
        finalizeJob = std::async(std::launch::async, [fp]() -> int {
            int r = encodeWrite(fp->oc, fp->vc, fp->vs, nullptr, fp->pkt);
            if (r >= 0 && fp->ac) r = encodeWrite(fp->oc, fp->ac, fp->as, nullptr, fp->pkt);
            int t = av_write_trailer(fp->oc);
            if (fp->oc->pb) avio_closep(&fp->oc->pb);
            // closing NVENC takes ~25 ms: here, not on the UI thread when step() releases the rest
            avcodec_free_context(&fp->vc);
            avcodec_free_context(&fp->ac);
            return r < 0 ? r : t;
        });
    }
    return true;
}

void Exporter::cancel() {
    if (!active || finalizing) return;
    active = false;
    release();
    plat::removeFile(path);
    if (sampleTimes.empty()) logf("export cancelado");
}
