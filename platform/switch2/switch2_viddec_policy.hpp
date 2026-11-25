#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace wili::switch2 {

enum class ViddecCodecKind {
    Unsupported = 0,
    H264,
    Vp9,
    Av1,
    Vp8,
};

struct ViddecProbeParams {
    ViddecCodecKind codec     = ViddecCodecKind::Unsupported;
    int width                 = 0;
    int height                = 0;
    int bitDepth              = 8;
    bool isYuv420             = true;
    int profile               = -1;
    bool hwdecEnabled         = true;
    bool runtimeFaultLatched  = false;
};

struct ViddecRouteDecision {
    bool useHardware          = false;
    ViddecCodecKind codec     = ViddecCodecKind::Unsupported;
    const char* reason        = "unsupported_codec";
    const char* decoderName   = "software";
    const char* transferMode  = "GLES3 FBO";
};

inline bool isWithin1080pBounds(int width, int height) {
    if (width <= 0 || height <= 0) return false;
    const int longSide  = width > height ? width : height;
    const int shortSide = width < height ? width : height;
    return longSide <= 1920 && shortSide <= 1088;
}

inline bool isWithin4kBounds(int width, int height) {
    if (width <= 0 || height <= 0) return false;
    const int longSide  = width > height ? width : height;
    const int shortSide = width < height ? width : height;
    return longSide <= 3840 && shortSide <= 2176;
}

inline const char* viddecDecoderNameForCodec(ViddecCodecKind codec) {
    switch (codec) {
        case ViddecCodecKind::H264: return "viddec:h264";
        case ViddecCodecKind::Vp9: return "viddec:vp9";
        case ViddecCodecKind::Av1: return "viddec:av1";
        case ViddecCodecKind::Vp8: return "viddec:vp8";
        case ViddecCodecKind::Unsupported:
        default: return "software";
    }
}

// Pure hardware-decode eligibility policy matching libounce <switch2/services/viddec.h>
// (no HEVC; 8-bit 4:2:0 only; H264/VP9/VP8 <= 1080p, AV1 <= 4K).
inline ViddecRouteDecision decideViddecRoute(const ViddecProbeParams& params) {
    ViddecRouteDecision decision{};
    decision.codec = params.codec;

    if (!params.hwdecEnabled) {
        decision.reason = "disabled_by_setting";
        return decision;
    }
    if (params.runtimeFaultLatched) {
        decision.reason = "runtime_fallback_latched";
        return decision;
    }
    if (params.width <= 0 || params.height <= 0) {
        decision.reason = "missing_dimensions";
        return decision;
    }
    if (!params.isYuv420 || params.bitDepth != 8) {
        decision.reason = "unsupported_pixel_format";
        return decision;
    }

    switch (params.codec) {
        case ViddecCodecKind::H264: {
            // Reject High 10 (110 / 2158), High 4:2:2 (122 / 2170), High 4:4:4 (144 / 244 / 44).
            if (params.profile == 110 || params.profile == (110 | (1 << 11)) || params.profile == 122 ||
                params.profile == (122 | (1 << 11)) || params.profile == 144 || params.profile == 244 ||
                params.profile == (244 | (1 << 11)) || params.profile == 44) {
                decision.reason = "unsupported_h264_profile";
                return decision;
            }
            if (!isWithin1080pBounds(params.width, params.height)) {
                decision.reason = "exceeds_1080p_limit";
                return decision;
            }
            break;
        }
        case ViddecCodecKind::Vp9: {
            // Only VP9 profile 0 (8-bit 4:2:0); reject profile 1..3.
            if (params.profile > 0) {
                decision.reason = "unsupported_vp9_profile";
                return decision;
            }
            if (!isWithin1080pBounds(params.width, params.height)) {
                decision.reason = "exceeds_1080p_limit";
                return decision;
            }
            break;
        }
        case ViddecCodecKind::Av1: {
            // Only AV1 Main profile (0), 8-bit 4:2:0.
            if (params.profile > 0) {
                decision.reason = "unsupported_av1_profile";
                return decision;
            }
            if (!isWithin4kBounds(params.width, params.height)) {
                decision.reason = "exceeds_4k_limit";
                return decision;
            }
            break;
        }
        case ViddecCodecKind::Vp8: {
            if (!isWithin1080pBounds(params.width, params.height)) {
                decision.reason = "exceeds_1080p_limit";
                return decision;
            }
            break;
        }
        case ViddecCodecKind::Unsupported:
        default:
            decision.reason = "unsupported_codec";
            return decision;
    }

    decision.useHardware  = true;
    decision.reason       = "viddec_nv12_copy";
    decision.decoderName  = viddecDecoderNameForCodec(params.codec);
    decision.transferMode = "viddec_nv12_copy";
    return decision;
}

// Color policy documented on viddecDecoderInitialize() in libounce <switch2/services/viddec.h>.
// Uses FFmpeg AVColorSpace / AVColorRange integer constants:
//   colorSpace: 1=BT709, 2=UNSPECIFIED, 4=FCC, 5=BT470BG, 6=SMPTE170M, 7=SMPTE240M, 9=BT2020_NCL, 10=BT2020_CL
//   colorRange: 0=UNSPECIFIED, 1=MPEG(limited), 2=JPEG(full)
// Returns viddec input_format (1..7): 1=BT601 limited, 2=BT601 full, 3=BT709 limited, 4=BT709 full, 5..7=BT2020.
inline uint32_t viddecColorPolicy(int colorSpace, int colorRange, int colorTrc, int width, int height) {
    (void)colorTrc;
    const bool isFullRange = (colorRange == 2);
    switch (colorSpace) {
        case 9:   // AVCOL_SPC_BT2020_NCL
        case 10:  // AVCOL_SPC_BT2020_CL
            return 5;
        case 1:   // AVCOL_SPC_BT709
            return isFullRange ? 4u : 3u;
        case 4:   // AVCOL_SPC_FCC
        case 5:   // AVCOL_SPC_BT470BG
        case 6:   // AVCOL_SPC_SMPTE170M
        case 7:   // AVCOL_SPC_SMPTE240M
            return isFullRange ? 2u : 1u;
        default:
            return (width >= 1920 || height >= 1080) ? 3u : 1u;
    }
}

inline void appendAnnexBStartCode(std::vector<uint8_t>& out, const uint8_t* nalu, size_t naluSize) {
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x01);
    out.insert(out.end(), nalu, nalu + naluSize);
}

inline bool startsWithAnnexBStartCode(const uint8_t* data, size_t size) {
    if (!data) return false;
    if (size >= 4 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x00 && data[3] == 0x01) return true;
    if (size >= 3 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01) return true;
    return false;
}

// Converts ISO-BMFF avcC extradata into Annex-B (00 00 00 01 + SPS/PPS NALUs) as
// required by viddecDecoderInitialize(). Sets outNalLengthSize = 0 if input is already Annex-B.
inline bool convertAvccExtradataToAnnexB(const uint8_t* data, size_t size, std::vector<uint8_t>& outAnnexB,
                                         uint8_t& outNalLengthSize) {
    outAnnexB.clear();
    outNalLengthSize = 0;
    if (!data || size == 0) return false;

    if (startsWithAnnexBStartCode(data, size)) {
        outAnnexB.assign(data, data + size);
        return true;
    }

    // Minimal avcC record is 7 bytes (version=1 + profile/compat/level + lenSizeMinusOne + numSps).
    if (size < 7 || data[0] != 1) return false;
    outNalLengthSize = static_cast<uint8_t>((data[4] & 0x03u) + 1u);

    size_t pos        = 5;
    const uint8_t numSps = static_cast<uint8_t>(data[pos++] & 0x1Fu);
    for (uint8_t i = 0; i < numSps; ++i) {
        if (pos + 2 > size) return false;
        const size_t naluLen = (static_cast<size_t>(data[pos]) << 8) | static_cast<size_t>(data[pos + 1]);
        pos += 2;
        if (pos + naluLen > size) return false;
        if (naluLen > 0) appendAnnexBStartCode(outAnnexB, data + pos, naluLen);
        pos += naluLen;
    }

    if (pos >= size) return !outAnnexB.empty();
    const uint8_t numPps = data[pos++];
    for (uint8_t i = 0; i < numPps; ++i) {
        if (pos + 2 > size) return false;
        const size_t naluLen = (static_cast<size_t>(data[pos]) << 8) | static_cast<size_t>(data[pos + 1]);
        pos += 2;
        if (pos + naluLen > size) return false;
        if (naluLen > 0) appendAnnexBStartCode(outAnnexB, data + pos, naluLen);
        pos += naluLen;
    }

    return !outAnnexB.empty();
}

// Converts an AVCC length-prefixed H.264 packet into Annex-B start-code NALUs,
// optionally prepending SPS/PPS on IDR slices if not already present in-band.
inline bool convertAvccPacketToAnnexB(const uint8_t* data, size_t size, uint8_t nalLengthSize,
                                      const std::vector<uint8_t>& annexBConfig, std::vector<uint8_t>& outPacket) {
    outPacket.clear();
    if (!data || size == 0) return false;

    if (nalLengthSize == 0 || startsWithAnnexBStartCode(data, size)) {
        outPacket.assign(data, data + size);
        return true;
    }
    if (nalLengthSize != 1 && nalLengthSize != 2 && nalLengthSize != 4) return false;

    outPacket.reserve(size + annexBConfig.size() + 16);
    bool hasIdr = false;
    bool hasSps = false;

    size_t pos = 0;
    while (pos + nalLengthSize <= size) {
        size_t naluLen = 0;
        for (uint8_t b = 0; b < nalLengthSize; ++b) {
            naluLen = (naluLen << 8) | static_cast<size_t>(data[pos + b]);
        }
        pos += nalLengthSize;
        if (naluLen == 0) continue;
        if (pos + naluLen > size) {
            outPacket.clear();
            return false;
        }
        const uint8_t nalType = data[pos] & 0x1Fu;
        if (nalType == 5) hasIdr = true;
        if (nalType == 7) hasSps = true;
        pos += naluLen;
    }
    if (pos != size) {
        outPacket.clear();
        return false;
    }

    if (hasIdr && !hasSps && !annexBConfig.empty()) {
        outPacket.insert(outPacket.end(), annexBConfig.begin(), annexBConfig.end());
    }

    pos = 0;
    while (pos + nalLengthSize <= size) {
        size_t naluLen = 0;
        for (uint8_t b = 0; b < nalLengthSize; ++b) {
            naluLen = (naluLen << 8) | static_cast<size_t>(data[pos + b]);
        }
        pos += nalLengthSize;
        if (naluLen == 0) continue;
        appendAnnexBStartCode(outPacket, data + pos, naluLen);
        pos += naluLen;
    }

    return !outPacket.empty();
}

// Parses ISO-BMFF av1C configuration box (at least 4 bytes, marker bit 0x80) for
// seq_profile, bit depth, and optional trailing configOBUs (e.g. Sequence Header).
inline bool parseAv1CConfigObus(const uint8_t* data, size_t size, int& outSeqProfile, int& outBitDepth,
                                 std::vector<uint8_t>& outConfigObus) {
    outConfigObus.clear();
    if (!data || size < 4) return false;
    if ((data[0] & 0x80u) == 0) return false;

    outSeqProfile        = static_cast<int>((data[1] >> 5) & 0x07u);
    const bool highDepth = (data[2] & 0x40u) != 0;
    const bool twelveBit = (data[2] & 0x20u) != 0;
    outBitDepth          = twelveBit ? 12 : (highDepth ? 10 : 8);
    if (size > 4) {
        outConfigObus.assign(data + 4, data + size);
    }
    return true;
}

// Fixed-capacity token -> lossless FFmpeg packet timestamp lookup so B-frame
// reordering in ViddecDecoder preserves exact pkt_timebase PTS/DTS/duration.
template <size_t Capacity = 128>
class ViddecTimestampRing {
public:
    struct Entry {
        bool valid        = false;
        int64_t tokenUs   = 0;
        int64_t pts       = 0;
        int64_t dts       = 0;
        int64_t duration  = 0;
    };

    void clear() {
        for (auto& e : entries_) e = Entry{};
        nextToken_ = 1;
        writeIdx_  = 0;
    }

    int64_t push(int64_t pts, int64_t dts, int64_t duration) {
        const int64_t token = nextToken_++;
        if (nextToken_ <= 0) nextToken_ = 1;
        entries_[writeIdx_] = Entry{true, token, pts, dts, duration};
        writeIdx_           = (writeIdx_ + 1) % Capacity;
        return token;
    }

    bool take(int64_t tokenUs, Entry& outEntry) {
        for (auto& e : entries_) {
            if (e.valid && e.tokenUs == tokenUs) {
                outEntry = e;
                e.valid  = false;
                return true;
            }
        }
        return false;
    }

private:
    std::array<Entry, Capacity> entries_{};
    int64_t nextToken_ = 1;
    size_t writeIdx_   = 0;
};

}  // namespace wili::switch2
