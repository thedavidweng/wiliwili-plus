#include <cstdint>
#include <string>
#include <vector>

#include "switch2_viddec_policy.hpp"
#include "test_check.hpp"

namespace {

using wili::switch2::ViddecCodecKind;
using wili::switch2::ViddecProbeParams;
using wili::switch2::ViddecTimestampRing;

void check_routing_policy() {
    // 1. 1080p 8-bit H.264 / VP9 / VP8 and up to 4K 8-bit AV1 qualify for Viddec.
    {
        ViddecProbeParams p{};
        p.codec  = ViddecCodecKind::H264;
        p.width  = 1920;
        p.height = 1080;
        const auto d = wili::switch2::decideViddecRoute(p);
        CHECK(d.useHardware);
        CHECK_EQ(std::string(d.decoderName), std::string("viddec:h264"));
        CHECK_EQ(std::string(d.transferMode), std::string("viddec_nv12_copy"));
    }
    {
        ViddecProbeParams p{};
        p.codec  = ViddecCodecKind::Av1;
        p.width  = 3840;
        p.height = 2160;
        p.profile = 0;
        const auto d = wili::switch2::decideViddecRoute(p);
        CHECK(d.useHardware);
        CHECK_EQ(std::string(d.decoderName), std::string("viddec:av1"));
    }
    {
        ViddecProbeParams p{};
        p.codec   = ViddecCodecKind::Vp9;
        p.width   = 1920;
        p.height  = 1080;
        p.profile = 0;
        const auto d = wili::switch2::decideViddecRoute(p);
        CHECK(d.useHardware);
        CHECK_EQ(std::string(d.decoderName), std::string("viddec:vp9"));
    }

    // 2. HEVC / 4K H264 / 4K VP9 / 10-bit profiles / disabled setting / fault latch all stay Software.
    {
        ViddecProbeParams p{};
        p.codec  = ViddecCodecKind::Unsupported;  // HEVC
        p.width  = 1920;
        p.height = 1080;
        const auto d = wili::switch2::decideViddecRoute(p);
        CHECK(!d.useHardware);
        CHECK_EQ(std::string(d.reason), std::string("unsupported_codec"));
    }
    {
        ViddecProbeParams p{};
        p.codec  = ViddecCodecKind::H264;
        p.width  = 3840;
        p.height = 2160;
        const auto d = wili::switch2::decideViddecRoute(p);
        CHECK(!d.useHardware);
        CHECK_EQ(std::string(d.reason), std::string("exceeds_1080p_limit"));
    }
    {
        ViddecProbeParams p{};
        p.codec   = ViddecCodecKind::H264;
        p.width   = 1920;
        p.height  = 1080;
        p.profile = 110;  // High 10
        const auto d = wili::switch2::decideViddecRoute(p);
        CHECK(!d.useHardware);
        CHECK_EQ(std::string(d.reason), std::string("unsupported_h264_profile"));
    }
    {
        ViddecProbeParams p{};
        p.codec    = ViddecCodecKind::Av1;
        p.width    = 1920;
        p.height   = 1080;
        p.bitDepth = 10;
        const auto d = wili::switch2::decideViddecRoute(p);
        CHECK(!d.useHardware);
        CHECK_EQ(std::string(d.reason), std::string("unsupported_pixel_format"));
    }
    {
        ViddecProbeParams p{};
        p.codec        = ViddecCodecKind::H264;
        p.width        = 1920;
        p.height       = 1080;
        p.hwdecEnabled = false;
        const auto d = wili::switch2::decideViddecRoute(p);
        CHECK(!d.useHardware);
        CHECK_EQ(std::string(d.reason), std::string("disabled_by_setting"));
    }
    {
        ViddecProbeParams p{};
        p.codec               = ViddecCodecKind::H264;
        p.width               = 1920;
        p.height              = 1080;
        p.runtimeFaultLatched = true;
        const auto d = wili::switch2::decideViddecRoute(p);
        CHECK(!d.useHardware);
        CHECK_EQ(std::string(d.reason), std::string("runtime_fallback_latched"));
    }
}

void check_color_and_bitstream_parsers() {
    CHECK_EQ(wili::switch2::viddecColorPolicy(1, 1, 1, 1920, 1080), 3u);
    CHECK_EQ(wili::switch2::viddecColorPolicy(1, 2, 1, 1920, 1080), 4u);
    CHECK_EQ(wili::switch2::viddecColorPolicy(2, 0, 2, 1920, 1080), 3u);
    CHECK_EQ(wili::switch2::viddecColorPolicy(2, 0, 2, 1280, 720), 1u);

    // Minimal valid avcC box (lengthSize=4, 1 SPS {0x67, 0x64}, 1 PPS {0x68, 0xee}).
    const std::vector<uint8_t> avcc = {
        0x01, 0x64, 0x00, 0x28, 0xff,
        0xe1, 0x00, 0x02, 0x67, 0x64,
        0x01, 0x00, 0x02, 0x68, 0xee,
    };
    std::vector<uint8_t> cfg;
    uint8_t nalLenSize = 0;
    CHECK(wili::switch2::convertAvccExtradataToAnnexB(avcc.data(), avcc.size(), cfg, nalLenSize));
    CHECK_EQ(nalLenSize, uint8_t(4));
    const std::vector<uint8_t> expectedCfg = {0, 0, 0, 1, 0x67, 0x64, 0, 0, 0, 1, 0x68, 0xee};
    CHECK(cfg == expectedCfg);

    // Length-prefixed IDR slice without SPS triggers config prepend + Annex-B start code.
    const std::vector<uint8_t> avccPkt = {0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0x84};
    std::vector<uint8_t> annexBPkt;
    CHECK(wili::switch2::convertAvccPacketToAnnexB(avccPkt.data(), avccPkt.size(), nalLenSize, cfg, annexBPkt));
    const std::vector<uint8_t> expectedPkt = {
        0, 0, 0, 1, 0x67, 0x64, 0, 0, 0, 1, 0x68, 0xee, 0, 0, 0, 1, 0x65, 0x88, 0x84,
    };
    CHECK(annexBPkt == expectedPkt);

    // Minimal av1C record: seq_profile=0, 8-bit, 2-byte config OBU tail.
    const std::vector<uint8_t> av1c = {0x81, 0x08, 0x0c, 0x00, 0x0a, 0x01};
    int seqProfile                  = -1;
    int bitDepth                    = 0;
    std::vector<uint8_t> obus;
    CHECK(wili::switch2::parseAv1CConfigObus(av1c.data(), av1c.size(), seqProfile, bitDepth, obus));
    CHECK_EQ(seqProfile, 0);
    CHECK_EQ(bitDepth, 8);
    CHECK_EQ(obus.size(), size_t(2));
}

void check_timestamp_ring_reordering() {
    ViddecTimestampRing<8> ring;
    const int64_t t1 = ring.push(1000, 1000, 33);
    const int64_t t2 = ring.push(3000, 1033, 33);
    const int64_t t3 = ring.push(2000, 1066, 33);

    ViddecTimestampRing<8>::Entry e{};
    // Reordered output returns t1 -> t3 -> t2 cleanly.
    CHECK(ring.take(t1, e) && e.pts == 1000 && e.dts == 1000);
    CHECK(ring.take(t3, e) && e.pts == 2000 && e.dts == 1066);
    CHECK(ring.take(t2, e) && e.pts == 3000 && e.dts == 1033);
    CHECK(!ring.take(t2, e));
}

void check_wiring() {
    const std::string cmake    = test_check::readSource("CMakeLists.txt");
    const std::string platform = test_check::readSource("cmake/Switch2Platform.cmake");
    CHECK(cmake.find("platform/switch2/switch2_viddec.cpp") != std::string::npos);
    CHECK(cmake.find("platform/switch2/switch2_lavc_wrap.cpp") != std::string::npos);
    CHECK(platform.find("-Wl,--wrap=avcodec_open2") != std::string::npos);
    CHECK(platform.find("-Wl,--wrap=avcodec_send_packet") != std::string::npos);
    CHECK(platform.find("-Wl,--wrap=avcodec_receive_frame") != std::string::npos);
    CHECK(platform.find("-Wl,--wrap=avcodec_flush_buffers") != std::string::npos);
}

}  // namespace

int main() {
    check_routing_policy();
    check_color_and_bitstream_parsers();
    check_timestamp_ring_reordering();
    check_wiring();
    return test_check::report("switch2_viddec");
}
