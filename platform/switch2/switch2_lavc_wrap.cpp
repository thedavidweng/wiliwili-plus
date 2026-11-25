extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>

int __real_avcodec_open2(AVCodecContext* avctx, const AVCodec* codec, AVDictionary** options);
int __real_avcodec_send_packet(AVCodecContext* avctx, const AVPacket* avpkt);
int __real_avcodec_receive_frame(AVCodecContext* avctx, AVFrame* frame);
void __real_avcodec_flush_buffers(AVCodecContext* avctx);
int __real_avcodec_close(AVCodecContext* avctx);
void __real_avcodec_free_context(AVCodecContext** avctx);
}

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <borealis/core/logger.hpp>

#include "switch2_viddec.hpp"
#include "switch2_viddec_policy.hpp"
#include "utils/boot_api.h"
#include "utils/platform_api.h"

namespace {

constexpr size_t kMaxSavedFallbackPackets = 16;

struct WrappedVideoSession {
    std::unique_ptr<wili::switch2::ViddecHardwareSession> hw;
    const AVCodec* originalCodec = nullptr;
    AVDictionary* savedOptions   = nullptr;

    wili::switch2::ViddecCodecKind codecKind = wili::switch2::ViddecCodecKind::Unsupported;
    std::string decoderName                  = "software";
    std::string transferMode                 = "GLES3 FBO";

    AVBSFContext* h264Bsf        = nullptr;
    uint8_t avccNalLenSize       = 0;
    std::vector<uint8_t> h264AnnexBConfig;
    std::vector<uint8_t> packetScratch;

    wili::switch2::ViddecTimestampRing<> tsRing;
    std::vector<AVPacket*> initialPackets;

    int inFlight                 = 0;
    bool draining                = false;
    bool eosSubmitted            = false;
    bool eofReached              = false;
    bool fallbackToSoftware      = false;

    ~WrappedVideoSession() {
        if (h264Bsf) {
            av_bsf_free(&h264Bsf);
            h264Bsf = nullptr;
        }
        if (savedOptions) {
            av_dict_free(&savedOptions);
            savedOptions = nullptr;
        }
        clearSavedPackets();
    }

    void clearSavedPackets() {
        for (AVPacket* pkt : initialPackets) {
            av_packet_free(&pkt);
        }
        initialPackets.clear();
    }
};

std::mutex& sessionsMutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<AVCodecContext*, std::unique_ptr<WrappedVideoSession>>& sessionsMap() {
    static std::unordered_map<AVCodecContext*, std::unique_ptr<WrappedVideoSession>> map;
    return map;
}

WrappedVideoSession* findSessionLocked(AVCodecContext* avctx) {
    auto& map = sessionsMap();
    auto it   = map.find(avctx);
    return it == map.end() ? nullptr : it->second.get();
}

wili::switch2::ViddecCodecKind mapCodecId(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_H264: return wili::switch2::ViddecCodecKind::H264;
        case AV_CODEC_ID_VP9: return wili::switch2::ViddecCodecKind::Vp9;
        case AV_CODEC_ID_AV1: return wili::switch2::ViddecCodecKind::Av1;
        case AV_CODEC_ID_VP8: return wili::switch2::ViddecCodecKind::Vp8;
        default: return wili::switch2::ViddecCodecKind::Unsupported;
    }
}

void inspectPixelFormat(const AVCodecContext* avctx, wili::switch2::ViddecCodecKind kind, int& outBitDepth,
                        bool& outIsYuv420, int& outProfile, std::vector<uint8_t>& outAv1Config) {
    outBitDepth = 8;
    outIsYuv420 = true;
    outProfile  = avctx->profile;
    outAv1Config.clear();

    if (avctx->bits_per_raw_sample > 8) {
        outBitDepth = avctx->bits_per_raw_sample;
    }
    if (avctx->pix_fmt != AV_PIX_FMT_NONE) {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(avctx->pix_fmt);
        if (desc && desc->nb_components >= 3) {
            outBitDepth = std::max(outBitDepth, desc->comp[0].depth);
            outIsYuv420 = (desc->flags & AV_PIX_FMT_FLAG_RGB) == 0 && desc->log2_chroma_w == 1 &&
                          desc->log2_chroma_h == 1;
        }
    }
    if (kind == wili::switch2::ViddecCodecKind::Av1 && avctx->extradata && avctx->extradata_size >= 4) {
        int av1Profile = 0;
        int av1Depth   = 8;
        if (wili::switch2::parseAv1CConfigObus(avctx->extradata, static_cast<size_t>(avctx->extradata_size),
                                                av1Profile, av1Depth, outAv1Config)) {
            if (outProfile < 0) outProfile = av1Profile;
            outBitDepth = std::max(outBitDepth, av1Depth);
        }
    }
}

void prepareH264AnnexB(AVCodecContext* avctx, WrappedVideoSession* sess, std::vector<uint8_t>& outConfig) {
    outConfig.clear();
    if (avctx->extradata && avctx->extradata_size > 0) {
        wili::switch2::convertAvccExtradataToAnnexB(avctx->extradata, static_cast<size_t>(avctx->extradata_size),
                                                    sess->h264AnnexBConfig, sess->avccNalLenSize);
        outConfig = sess->h264AnnexBConfig;
    }

    const AVBitStreamFilter* bsf = av_bsf_get_by_name("h264_mp4toannexb");
    if (bsf && av_bsf_alloc(bsf, &sess->h264Bsf) >= 0) {
        if (avcodec_parameters_from_context(sess->h264Bsf->par_in, avctx) >= 0 &&
            av_bsf_init(sess->h264Bsf) >= 0) {
            if (sess->h264Bsf->par_out && sess->h264Bsf->par_out->extradata &&
                sess->h264Bsf->par_out->extradata_size > 0) {
                outConfig.assign(sess->h264Bsf->par_out->extradata,
                                 sess->h264Bsf->par_out->extradata + sess->h264Bsf->par_out->extradata_size);
                sess->h264AnnexBConfig = outConfig;
            }
            return;
        }
        av_bsf_free(&sess->h264Bsf);
        sess->h264Bsf = nullptr;
    }
}

bool activateSoftwareFallback(AVCodecContext* avctx, WrappedVideoSession* sess, const char* reason) {
    const std::string msg = fmt::format("falling back to software decoder ({})", reason ? reason : "unknown");
    brls::Logger::warning("switch2_viddec: {}", msg);
    wiliwili_boot_note("viddec", msg.c_str());
    wiliwili_report_viddec_telemetry("software", "GLES3 FBO");

    if (sess->hw) {
        sess->hw->close();
        sess->hw.reset();
    }
    if (sess->h264Bsf) {
        av_bsf_free(&sess->h264Bsf);
        sess->h264Bsf = nullptr;
    }
    sess->fallbackToSoftware = true;

    AVDictionary* opts = nullptr;
    if (sess->savedOptions) av_dict_copy(&opts, sess->savedOptions, 0);
    const int rc = __real_avcodec_open2(avctx, sess->originalCodec, opts ? &opts : nullptr);
    if (opts) av_dict_free(&opts);
    if (rc < 0) {
        sess->clearSavedPackets();
        return false;
    }

    for (AVPacket* pkt : sess->initialPackets) {
        __real_avcodec_send_packet(avctx, pkt);
    }
    sess->clearSavedPackets();
    return true;
}

bool prepareSubmitBytes(WrappedVideoSession* sess, const AVPacket* avpkt, const uint8_t*& outData, size_t& outSize) {
    if (sess->codecKind != wili::switch2::ViddecCodecKind::H264) {
        outData = avpkt->data;
        outSize = static_cast<size_t>(avpkt->size);
        return outData != nullptr && outSize > 0;
    }

    if (sess->h264Bsf) {
        AVPacket* pktCopy = av_packet_clone(avpkt);
        if (!pktCopy) return false;
        int rc = av_bsf_send_packet(sess->h264Bsf, pktCopy);
        if (rc < 0) {
            av_packet_free(&pktCopy);
            return false;
        }
        sess->packetScratch.clear();
        while ((rc = av_bsf_receive_packet(sess->h264Bsf, pktCopy)) >= 0) {
            if (pktCopy->data && pktCopy->size > 0) {
                sess->packetScratch.insert(sess->packetScratch.end(), pktCopy->data, pktCopy->data + pktCopy->size);
            }
            av_packet_unref(pktCopy);
        }
        av_packet_free(&pktCopy);
        if (rc != AVERROR(EAGAIN) && rc != AVERROR_EOF) return false;
        outData = sess->packetScratch.data();
        outSize = sess->packetScratch.size();
        return !sess->packetScratch.empty();
    }

    if (!wili::switch2::convertAvccPacketToAnnexB(avpkt->data, static_cast<size_t>(avpkt->size), sess->avccNalLenSize,
                                                  sess->h264AnnexBConfig, sess->packetScratch)) {
        return false;
    }
    outData = sess->packetScratch.data();
    outSize = sess->packetScratch.size();
    return !sess->packetScratch.empty();
}

}  // namespace

extern "C" {

int __wrap_avcodec_open2(AVCodecContext* avctx, const AVCodec* codec, AVDictionary** options) {
    if (!avctx || !codec || avctx->codec_type != AVMEDIA_TYPE_VIDEO || !wiliwili_viddec_enabled()) {
        return __real_avcodec_open2(avctx, codec, options);
    }

    const AVCodecID codecId = codec->id != AV_CODEC_ID_NONE ? codec->id : avctx->codec_id;
    const auto kind         = mapCodecId(codecId);

    int bitDepth  = 8;
    bool isYuv420 = true;
    int profile   = avctx->profile;
    std::vector<uint8_t> av1ConfigObus;
    inspectPixelFormat(avctx, kind, bitDepth, isYuv420, profile, av1ConfigObus);

    wili::switch2::ViddecProbeParams probe{};
    probe.codec               = kind;
    probe.width               = avctx->width;
    probe.height              = avctx->height;
    probe.bitDepth            = bitDepth;
    probe.isYuv420            = isYuv420;
    probe.profile             = profile;
    probe.hwdecEnabled        = true;
    probe.runtimeFaultLatched = false;

    const auto decision = wili::switch2::decideViddecRoute(probe);
    if (!decision.useHardware) {
        if (kind == wili::switch2::ViddecCodecKind::H264 || kind == wili::switch2::ViddecCodecKind::Av1 ||
            kind == wili::switch2::ViddecCodecKind::Vp9 || codecId == AV_CODEC_ID_HEVC) {
            const std::string msg = fmt::format("routing codec_id={} ({}x{}) to software ({})",
                                                static_cast<int>(codecId), avctx->width, avctx->height, decision.reason);
            brls::Logger::info("switch2_viddec: {}", msg);
            wiliwili_boot_note("viddec", msg.c_str());
        }
        wiliwili_report_viddec_telemetry(decision.decoderName, decision.transferMode);
        return __real_avcodec_open2(avctx, codec, options);
    }

    auto sess           = std::make_unique<WrappedVideoSession>();
    sess->originalCodec = codec;
    sess->codecKind     = kind;
    sess->decoderName   = decision.decoderName;
    if (options && *options) {
        av_dict_copy(&sess->savedOptions, *options, 0);
    }

    std::vector<uint8_t> codecConfig;
    if (kind == wili::switch2::ViddecCodecKind::H264) {
        prepareH264AnnexB(avctx, sess.get(), codecConfig);
    } else if (kind == wili::switch2::ViddecCodecKind::Av1) {
        codecConfig = std::move(av1ConfigObus);
    }

    wili::switch2::ViddecOpenParams openParams{};
    openParams.codec       = kind;
    openParams.width       = static_cast<uint32_t>(avctx->width);
    openParams.height      = static_cast<uint32_t>(avctx->height);
    openParams.frameRate   = (avctx->framerate.num > 0 && avctx->framerate.den > 0)
                                 ? static_cast<uint32_t>(avctx->framerate.num / avctx->framerate.den)
                                 : 60u;
    openParams.inputFormat = wili::switch2::viddecColorPolicy(avctx->colorspace, avctx->color_range, avctx->color_trc,
                                                              avctx->width, avctx->height);
    openParams.codecConfig = std::move(codecConfig);

    sess->hw = std::make_unique<wili::switch2::ViddecHardwareSession>();
    std::string err;
    if (!sess->hw->open(openParams, &err)) {
        brls::Logger::warning("switch2_viddec: open failed ({}), using software fallback", err);
        sess.reset();
        wiliwili_report_viddec_telemetry("software", "GLES3 FBO");
        return __real_avcodec_open2(avctx, codec, options);
    }

    avctx->codec        = codec;
    avctx->codec_id     = codecId;
    avctx->pix_fmt      = AV_PIX_FMT_NV12;
    avctx->sw_pix_fmt   = AV_PIX_FMT_NV12;
    avctx->coded_width  = avctx->width;
    avctx->coded_height = avctx->height;

    sess->transferMode = std::string("viddec_nv12_copy/") + sess->hw->tilingModeName();
    wiliwili_report_viddec_telemetry(sess->decoderName.c_str(), sess->transferMode.c_str());

    {
        std::lock_guard<std::mutex> lock(sessionsMutex());
        sessionsMap()[avctx] = std::move(sess);
    }
    return 0;
}

int __wrap_avcodec_send_packet(AVCodecContext* avctx, const AVPacket* avpkt) {
    std::lock_guard<std::mutex> lock(sessionsMutex());
    WrappedVideoSession* sess = findSessionLocked(avctx);
    if (!sess || sess->fallbackToSoftware) {
        return __real_avcodec_send_packet(avctx, avpkt);
    }

    // Drain/EOS request (avpkt == nullptr or empty packet).
    if (!avpkt || (avpkt->data == nullptr && avpkt->size == 0)) {
        sess->draining = true;
        if (!sess->eosSubmitted) {
            bool busy = false;
            if (sess->hw->submitPacket(nullptr, 0, 0, true, &busy)) {
                sess->eosSubmitted = true;
            }
            // If busy, receive_frame retries EOS cleanly once slots drain.
        }
        return 0;
    }

    const uint8_t* submitData = nullptr;
    size_t submitSize         = 0;
    if (!prepareSubmitBytes(sess, avpkt, submitData, submitSize)) {
        if (sess->hw->emittedCount() == 0 && activateSoftwareFallback(avctx, sess, "packet conversion failed")) {
            return __real_avcodec_send_packet(avctx, avpkt);
        }
        return AVERROR_INVALIDDATA;
    }

    const int64_t tokenUs = sess->tsRing.push(avpkt->pts, avpkt->dts, avpkt->duration);
    bool busy             = false;
    if (!sess->hw->submitPacket(submitData, submitSize, tokenUs, false, &busy)) {
        if (busy) {
            // Caller retains avpkt under standard FFmpeg EAGAIN semantics.
            return AVERROR(EAGAIN);
        }
        if (sess->hw->emittedCount() == 0 && activateSoftwareFallback(avctx, sess, "submitPacket failed")) {
            return __real_avcodec_send_packet(avctx, avpkt);
        }
        return AVERROR_INVALIDDATA;
    }

    if (sess->hw->emittedCount() == 0 && sess->initialPackets.size() < kMaxSavedFallbackPackets) {
        AVPacket* copy = av_packet_clone(avpkt);
        if (copy) sess->initialPackets.push_back(copy);
    } else if (sess->hw->emittedCount() > 0 && !sess->initialPackets.empty()) {
        sess->clearSavedPackets();
    }

    ++sess->inFlight;
    return 0;
}

int __wrap_avcodec_receive_frame(AVCodecContext* avctx, AVFrame* frame) {
    std::lock_guard<std::mutex> lock(sessionsMutex());
    WrappedVideoSession* sess = findSessionLocked(avctx);
    if (!sess || sess->fallbackToSoftware) {
        return __real_avcodec_receive_frame(avctx, frame);
    }

    if (sess->eofReached) {
        return AVERROR_EOF;
    }

    if (sess->draining && !sess->eosSubmitted) {
        bool busy = false;
        if (sess->hw->submitPacket(nullptr, 0, 0, true, &busy)) {
            sess->eosSubmitted = true;
        }
    }

    const int waitMs = (sess->draining || sess->inFlight >= 3) ? 12 : 0;
    u32 slot         = 0;
    ViddecOutputProperties props{};
    const int acquireRes = sess->hw->acquireReadyFrame(waitMs, &slot, &props);
    if (acquireRes == 0) {
        return (sess->draining && sess->inFlight == 0 && sess->eosSubmitted) ? AVERROR_EOF : AVERROR(EAGAIN);
    }
    if (acquireRes < 0) {
        if (sess->hw->emittedCount() == 0 && activateSoftwareFallback(avctx, sess, "acquireReadyFrame failed")) {
            return __real_avcodec_receive_frame(avctx, frame);
        }
        return AVERROR_EXTERNAL;
    }

    if (props.end_of_stream && props.crop_width == 0 && props.crop_height == 0) {
        sess->hw->releaseSlot(slot);
        sess->eofReached = true;
        return AVERROR_EOF;
    }

    const int outW = static_cast<int>(props.crop_width > 0 ? props.crop_width
                                                           : (props.width > 0 ? props.width : avctx->width));
    const int outH = static_cast<int>(props.crop_height > 0 ? props.crop_height
                                                            : (props.height > 0 ? props.height : avctx->height));

    av_frame_unref(frame);
    frame->format              = AV_PIX_FMT_NV12;
    frame->width               = outW;
    frame->height              = outH;
    frame->colorspace          = avctx->colorspace;
    frame->color_range         = avctx->color_range;
    frame->color_primaries     = avctx->color_primaries;
    frame->color_trc           = avctx->color_trc;
    frame->sample_aspect_ratio = avctx->sample_aspect_ratio;

    avctx->width   = outW;
    avctx->height  = outH;
    avctx->pix_fmt = AV_PIX_FMT_NV12;

    const int allocRc =
        avctx->get_buffer2 ? avctx->get_buffer2(avctx, frame, 0) : avcodec_default_get_buffer2(avctx, frame, 0);
    if (allocRc < 0) {
        sess->hw->releaseSlot(slot);
        return allocRc;
    }

    if (!sess->hw->copyNv12To(slot, frame->data[0], static_cast<size_t>(frame->linesize[0]), frame->data[1],
                              static_cast<size_t>(frame->linesize[1]))) {
        sess->hw->releaseSlot(slot);
        av_frame_unref(frame);
        if (sess->hw->emittedCount() == 1 && activateSoftwareFallback(avctx, sess, "copyNv12To failed")) {
            return __real_avcodec_receive_frame(avctx, frame);
        }
        return AVERROR_EXTERNAL;
    }

    sess->hw->releaseSlot(slot);
    if (sess->inFlight > 0) --sess->inFlight;

    wili::switch2::ViddecTimestampRing<>::Entry tsEntry{};
    const int64_t tokenUs = props.timestamp_ns / 1000LL;
    if (sess->tsRing.take(tokenUs, tsEntry)) {
        frame->pts                   = tsEntry.pts;
        frame->pkt_dts               = tsEntry.dts;
        frame->duration              = tsEntry.duration;
        frame->best_effort_timestamp = (tsEntry.pts != AV_NOPTS_VALUE) ? tsEntry.pts : tsEntry.dts;
    } else {
        frame->pts = av_rescale_q(props.timestamp_ns / 1000LL, AVRational{1, 1000000},
                                  avctx->pkt_timebase.den > 0 ? avctx->pkt_timebase : AVRational{1, 1000});
        frame->best_effort_timestamp = frame->pts;
    }

    if (props.end_of_stream) {
        sess->eofReached = true;
    }
    return 0;
}

void __wrap_avcodec_flush_buffers(AVCodecContext* avctx) {
    std::lock_guard<std::mutex> lock(sessionsMutex());
    WrappedVideoSession* sess = findSessionLocked(avctx);
    if (!sess || sess->fallbackToSoftware) {
        __real_avcodec_flush_buffers(avctx);
        return;
    }

    if (sess->h264Bsf) {
        av_bsf_flush(sess->h264Bsf);
    }
    sess->tsRing.clear();
    sess->clearSavedPackets();
    sess->inFlight     = 0;
    sess->draining     = false;
    sess->eosSubmitted = false;
    sess->eofReached   = false;
    if (sess->hw && !sess->hw->flush()) {
        activateSoftwareFallback(avctx, sess, "flush failed");
    }
}

int __wrap_avcodec_close(AVCodecContext* avctx) {
    {
        std::lock_guard<std::mutex> lock(sessionsMutex());
        auto& map = sessionsMap();
        auto it   = map.find(avctx);
        if (it != map.end()) {
            const bool fellBack = it->second->fallbackToSoftware;
            if (it->second->hw) {
                const std::string msg = fmt::format("closed {} (submitted={}, emitted={}, lastCopy={}us)",
                                                    it->second->decoderName, it->second->hw->submittedCount(),
                                                    it->second->hw->emittedCount(), it->second->hw->lastCopyUs());
                brls::Logger::info("switch2_viddec: {}", msg);
                wiliwili_boot_note("viddec", msg.c_str());
            }
            map.erase(it);
            wiliwili_report_viddec_telemetry("software", "GLES3 FBO");
            if (!fellBack && avctx) {
                avctx->codec = nullptr;
            }
            if (!fellBack) return 0;
        }
    }
    return __real_avcodec_close(avctx);
}

void __wrap_avcodec_free_context(AVCodecContext** avctxPtr) {
    if (avctxPtr && *avctxPtr) {
        AVCodecContext* ctx = *avctxPtr;
        bool skipRealClose  = false;
        {
            std::lock_guard<std::mutex> lock(sessionsMutex());
            auto& map = sessionsMap();
            auto it   = map.find(ctx);
            if (it != map.end()) {
                skipRealClose = !it->second->fallbackToSoftware;
                if (it->second->hw) {
                    const std::string msg = fmt::format("freed {} (submitted={}, emitted={}, lastCopy={}us)",
                                                        it->second->decoderName, it->second->hw->submittedCount(),
                                                        it->second->hw->emittedCount(), it->second->hw->lastCopyUs());
                    brls::Logger::info("switch2_viddec: {}", msg);
                    wiliwili_boot_note("viddec", msg.c_str());
                }
                map.erase(it);
                wiliwili_report_viddec_telemetry("software", "GLES3 FBO");
            }
        }
        if (skipRealClose) {
            ctx->codec = nullptr;
        }
    }
    __real_avcodec_free_context(avctxPtr);
}

}  // extern "C"
