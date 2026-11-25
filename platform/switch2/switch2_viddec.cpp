#include "switch2_viddec.hpp"

#include <cstdlib>
#include <cstring>
#include <mutex>

#include <borealis/core/logger.hpp>
#include <borealis/core/time.hpp>

#include "utils/boot_api.h"

namespace wili::switch2 {

namespace {

constexpr size_t kWorkMemorySize   = 4 * 1024 * 1024;  // 4 MiB, 4 KiB page-aligned
constexpr size_t kPageAlignment    = 0x1000;
constexpr u64 kOneMillisecondNs    = 1000000ULL;

ViddecCodec toLibounceCodec(ViddecCodecKind kind) {
    switch (kind) {
        case ViddecCodecKind::H264: return ViddecCodec_H264;
        case ViddecCodecKind::Vp9: return ViddecCodec_Vp9;
        case ViddecCodecKind::Av1: return ViddecCodec_Av1;
        case ViddecCodecKind::Vp8: return ViddecCodec_Vp8;
        case ViddecCodecKind::Unsupported:
        default: return ViddecCodec_H264;
    }
}

size_t alignUp(size_t value, size_t alignment) {
    if (alignment <= 1) return value;
    const size_t rem = value % alignment;
    return rem == 0 ? value : (value + (alignment - rem));
}

bool ensureProcessViddecInitialized(std::string& errorOut) {
    static std::mutex sInitMutex;
    static bool sInitialized = false;

    std::lock_guard<std::mutex> lock(sInitMutex);
    if (sInitialized) return true;

    // viddecInitialize() opens the single GSV1 VideoDecoder creator for this root
    // session (gsv.h: "Open the creator only once for each root initialization").
    // Never call viddecExit() per stream: _viddecCleanup tears down creator access
    // and calls gsvExit(), which disrupts OunceVK's shared GSV1 session mid-run.
    const Result rc = viddecInitialize();
    if (R_FAILED(rc)) {
        errorOut = fmt::format("viddecInitialize failed: 0x{:x}", rc);
        return false;
    }
    sInitialized = true;
    wiliwili_boot_note("viddec", "viddecInitialize ok (process-wide creator open)");
    return true;
}

std::string hexPrefix(const std::vector<uint8_t>& bytes, size_t maxBytes = 8) {
    std::string out;
    const size_t n = bytes.size() < maxBytes ? bytes.size() : maxBytes;
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) out.push_back(' ');
        out += fmt::format("{:02x}", bytes[i]);
    }
    return out.empty() ? std::string("none") : out;
}

}  // namespace

ViddecHardwareSession::~ViddecHardwareSession() { close(); }

bool ViddecHardwareSession::open(const ViddecOpenParams& params, std::string* errorOut) {
    close();

    auto setErr = [&](const std::string& msg) {
        if (errorOut) *errorOut = msg;
        brls::Logger::warning("switch2_viddec: {}", msg);
        wiliwili_boot_note("viddec", msg.c_str());
    };

    if (params.codec == ViddecCodecKind::Unsupported || params.width == 0 || params.height == 0) {
        setErr("invalid codec or dimensions for ViddecDecoder");
        return false;
    }

    width_          = params.width;
    height_         = params.height;
    poolCount_      = VIDDEC_MAX_IMAGES;
    submittedCount_ = 0;
    emittedCount_   = 0;
    lastCopyUs_     = 0;
    hasPendingSlot_ = false;
    started_        = false;

    std::string initErr;
    if (!ensureProcessViddecInitialized(initErr)) {
        setErr(initErr);
        return false;
    }
    viddecInitHeld_ = true;

    Result rc = gsvOpenSync(&sync_);
    if (R_FAILED(rc)) {
        setErr(fmt::format("gsvOpenSync failed: 0x{:x}", rc));
        close();
        return false;
    }
    gsvSyncOpened_ = true;

    rc = viddecOpenDecoder(&decoder_);
    if (R_FAILED(rc)) {
        setErr(fmt::format("viddecOpenDecoder failed: 0x{:x}", rc));
        close();
        return false;
    }

    // Prefer pitch-linear NV12 so viddecCopyImageNv12 can stream rows cleanly;
    // fall back to block-linear if the service rejects pitch-linear for this mode.
    GsvDecodeImagePreference pref{};
    ViddecTilingMode selectedTiling = ViddecTilingMode_PitchLinear;
    u64 poolSize                    = 0;
    u64 poolAlign                   = kPageAlignment;

    auto tryPoolLayout = [&](ViddecTilingMode tiling, const char* label) -> bool {
        pref = GsvDecodeImagePreference{};
        Result prc = viddecMakeImagePreference(&pref, params.width, params.height, ViddecOutputFormat_Nv12, tiling);
        if (R_FAILED(prc)) return false;

        u64 sz = 0;
        u64 al = kPageAlignment;
        prc    = viddecGetImagePoolSize(&pref, poolCount_, &sz, &al);
        if (R_FAILED(prc) || sz == 0) return false;

        const size_t alignedAlign = alignUp(static_cast<size_t>(al < kPageAlignment ? kPageAlignment : al), kPageAlignment);
        const size_t alignedSize  = alignUp(static_cast<size_t>(sz), alignedAlign);
        void* backing             = std::aligned_alloc(alignedAlign, alignedSize);
        if (!backing) return false;
        std::memset(backing, 0, alignedSize);

        prc = viddecImagePoolCreate(&pool_, &pref, poolCount_, backing, alignedSize);
        if (R_FAILED(prc)) {
            std::free(backing);
            return false;
        }

        poolBacking_     = backing;
        poolBackingSize_ = alignedSize;
        selectedTiling   = tiling;
        tilingModeName_  = label;
        poolSize         = alignedSize;
        poolAlign        = alignedAlign;
        return true;
    };

    if (!tryPoolLayout(ViddecTilingMode_PitchLinear, "nv12_pitch_linear") &&
        !tryPoolLayout(ViddecTilingMode_BlockLinear, "nv12_block_linear")) {
        setErr("viddecImagePoolCreate failed for both pitch-linear and block-linear NV12");
        close();
        return false;
    }
    (void)selectedTiling;
    (void)poolSize;
    (void)poolAlign;

    workSize_ = alignUp(kWorkMemorySize, kPageAlignment);
    workMem_  = std::aligned_alloc(kPageAlignment, workSize_);
    if (!workMem_) {
        setErr("failed to allocate page-aligned viddec work memory");
        close();
        return false;
    }
    std::memset(workMem_, 0, workSize_);

    ViddecDecoderConfig cfg{};
    cfg.codec          = toLibounceCodec(params.codec);
    cfg.input_format   = params.inputFormat;
    cfg.output_format  = ViddecOutputFormat_Nv12;
    cfg.output_mode    = 1;
    cfg.width          = params.width;
    cfg.height         = params.height;
    cfg.frame_rate     = params.frameRate > 0 ? params.frameRate : 60;
    cfg.max_input_size = params.maxInputSize > 0 ? params.maxInputSize : (2ULL * 1024ULL * 1024ULL);

    const void* cfgPtr   = params.codecConfig.empty() ? nullptr : params.codecConfig.data();
    const size_t cfgSize = params.codecConfig.size();
    rc                   = viddecDecoderInitialize(&decoder_, &cfg, workMem_, workSize_, cfgPtr, cfgSize);
    if (R_FAILED(rc)) {
        setErr(fmt::format("viddecDecoderInitialize failed: 0x{:x} (codec={}, {}x{}, cfg={}B head=[{}])", rc,
                           static_cast<int>(cfg.codec), cfg.width, cfg.height, cfgSize,
                           hexPrefix(params.codecConfig)));
        close();
        return false;
    }

    if (!registerAllSlots()) {
        setErr("viddecDecoderRegisterImage failed");
        close();
        return false;
    }

    rc = viddecDecoderStart(&decoder_);
    if (R_FAILED(rc)) {
        setErr(fmt::format("viddecDecoderStart failed: 0x{:x}", rc));
        close();
        return false;
    }
    started_ = true;
    open_    = true;

    const std::string openedMsg = fmt::format(
        "opened {} ({}x{}@{} cfg={}B pool={} tiling={})", viddecDecoderNameForCodec(params.codec), cfg.width,
        cfg.height, cfg.frame_rate, cfgSize, poolCount_, tilingModeName_);
    brls::Logger::info("switch2_viddec: {}", openedMsg);
    wiliwili_boot_note("viddec", openedMsg.c_str());
    return true;
}

bool ViddecHardwareSession::registerAllSlots() {
    for (u32 slot = 0; slot < poolCount_; ++slot) {
        const u32 imageId = viddecImagePoolGetImageId(&pool_, slot);
        const Result rc   = viddecDecoderRegisterImage(&decoder_, slot, imageId);
        if (R_FAILED(rc)) {
            brls::Logger::warning("switch2_viddec: viddecDecoderRegisterImage(slot={}) failed: 0x{:x}", slot, rc);
            return false;
        }
    }
    return true;
}

void ViddecHardwareSession::drainLocalSlotQueue() {
    u32 slot = 0;
    GsvNativeSync producer{};
    while (R_SUCCEEDED(viddecDecoderAcquireImage(&decoder_, &slot, &producer))) {
    }
    hasPendingSlot_ = false;
}

void ViddecHardwareSession::unregisterAllSlots() {
    for (u32 slot = 0; slot < poolCount_; ++slot) {
        if (decoder_.images[slot].registered) {
            viddecDecoderUnregisterImage(&decoder_, slot);
        }
    }
}

void ViddecHardwareSession::freeWorkMemorySafely() {
    if (!workMem_) return;
    // Wait briefly until the kernel restores RW permission on the released transfer memory.
    for (int i = 0; i < 50; ++i) {
        MemoryInfo info{};
        u32 pageInfo = 0;
        if (R_SUCCEEDED(svcQueryMemory(&info, &pageInfo, reinterpret_cast<u64>(workMem_))) &&
            (info.perm & Perm_Rw) == Perm_Rw) {
            std::free(workMem_);
            workMem_  = nullptr;
            workSize_ = 0;
            return;
        }
        svcSleepThread(kOneMillisecondNs);
    }
    // Keep memory leaked safely rather than crashing if the kernel has not restored RW perm.
    brls::Logger::warning("switch2_viddec: skipping free(workMem_) because transfer memory permission not yet Perm_Rw");
    workMem_  = nullptr;
    workSize_ = 0;
}

void ViddecHardwareSession::close() {
    if (started_) {
        viddecDecoderStop(&decoder_);
        started_ = false;
    }

    if (decoder_.s.session != INVALID_HANDLE || decoder_.initialized) {
        unregisterAllSlots();
        viddecDecoderClose(&decoder_);
    }
    decoder_       = ViddecDecoder{};
    hasPendingSlot_ = false;

    freeWorkMemorySafely();

    if (poolBacking_) {
        const Result prc = viddecImagePoolClose(&pool_);
        if (R_FAILED(prc)) {
            brls::Logger::warning("switch2_viddec: viddecImagePoolClose failed: 0x{:x}", prc);
        } else {
            std::free(poolBacking_);
        }
        poolBacking_     = nullptr;
        poolBackingSize_ = 0;
    }
    pool_ = ViddecImagePool{};

    if (gsvSyncOpened_) {
        gsvSyncClose(&sync_);
        sync_          = GsvSync{};
        gsvSyncOpened_ = false;
    }

    viddecInitHeld_ = false;

    open_           = false;
    tilingModeName_ = "none";
}

bool ViddecHardwareSession::submitPacket(const uint8_t* data, size_t size, int64_t tokenUs, bool eos, bool* outBusy) {
    if (outBusy) *outBusy = false;
    if (!open_) return false;

    const s64 timestampNs = tokenUs * 1000LL;
    const Result rc       = viddecDecoderSubmit(&decoder_, data, size, timestampNs, eos, nullptr);
    if (rc == VIDDEC_RESULT_SUBMIT_BUSY) {
        if (outBusy) *outBusy = true;
        return false;
    }
    if (R_FAILED(rc)) {
        brls::Logger::warning("switch2_viddec: viddecDecoderSubmit(size={}, eos={}) failed: 0x{:x}", size, eos, rc);
        return false;
    }
    ++submittedCount_;
    return true;
}

int ViddecHardwareSession::acquireReadyFrame(int timeoutMs, uint32_t* outSlot, ViddecOutputProperties* outProps) {
    if (!open_ || !outSlot || !outProps) return -1;

    if (!hasPendingSlot_) {
        const Result arc = viddecDecoderAcquireImage(&decoder_, &pendingSlot_, &pendingProducer_);
        if (arc == VIDDEC_RESULT_NO_IMAGE) {
            return 0;
        }
        if (R_FAILED(arc)) {
            brls::Logger::warning("switch2_viddec: viddecDecoderAcquireImage failed: 0x{:x}", arc);
            return -1;
        }
        hasPendingSlot_ = true;
    }

    bool reached = false;
    Result src   = gsvSyncCheckNative(&sync_, &pendingProducer_, &reached);
    if (R_FAILED(src)) {
        brls::Logger::warning("switch2_viddec: gsvSyncCheckNative failed: 0x{:x}", src);
        return -1;
    }

    if (!reached) {
        if (timeoutMs <= 0) return 0;
        src = gsvSyncWaitNative(&sync_, &pendingProducer_, static_cast<u64>(timeoutMs) * kOneMillisecondNs);
        if (src == KERNELRESULT(TimedOut)) return 0;
        if (R_FAILED(src)) {
            brls::Logger::warning("switch2_viddec: gsvSyncWaitNative failed: 0x{:x}", src);
            return -1;
        }
    }

    const Result prc = viddecDecoderGetOutputProperties(&decoder_, pendingSlot_, outProps);
    if (R_FAILED(prc)) {
        brls::Logger::warning("switch2_viddec: viddecDecoderGetOutputProperties(slot={}) failed: 0x{:x}", pendingSlot_,
                              prc);
        return -1;
    }

    *outSlot        = pendingSlot_;
    hasPendingSlot_ = false;
    ++emittedCount_;
    return 1;
}

bool ViddecHardwareSession::copyNv12To(uint32_t slot, uint8_t* dstY, size_t dstYPitch, uint8_t* dstUv,
                                       size_t dstUvPitch) {
    if (!open_ || !dstY || !dstUv) return false;
    const brls::Time startUs = brls::getCPUTimeUsec();
    const Result rc          = viddecImagePoolReadNv12(&pool_, slot, dstY, dstYPitch, dstUv, dstUvPitch, nullptr);
    const brls::Time endUs   = brls::getCPUTimeUsec();
    if (endUs >= startUs) lastCopyUs_ = static_cast<uint64_t>(endUs - startUs);
    if (R_FAILED(rc)) {
        brls::Logger::warning("switch2_viddec: viddecImagePoolReadNv12(slot={}) failed: 0x{:x}", slot, rc);
        return false;
    }
    return true;
}

bool ViddecHardwareSession::releaseSlot(uint32_t slot) {
    if (!open_) return false;
    static const GsvNativeSync kEmptyConsumer{};
    const Result rc = viddecDecoderReleaseImage(&decoder_, slot, &kEmptyConsumer);
    if (R_FAILED(rc)) {
        brls::Logger::warning("switch2_viddec: viddecDecoderReleaseImage(slot={}) failed: 0x{:x}", slot, rc);
        return false;
    }
    return true;
}

bool ViddecHardwareSession::flush() {
    if (!open_) return false;
    if (started_) {
        viddecDecoderStop(&decoder_);
        started_ = false;
    }
    drainLocalSlotQueue();
    unregisterAllSlots();

    Result rc = viddecDecoderFlush(&decoder_);
    if (R_FAILED(rc)) {
        brls::Logger::warning("switch2_viddec: viddecDecoderFlush failed: 0x{:x}", rc);
        return false;
    }
    if (!registerAllSlots()) return false;

    rc = viddecDecoderStart(&decoder_);
    if (R_FAILED(rc)) {
        brls::Logger::warning("switch2_viddec: viddecDecoderStart after flush failed: 0x{:x}", rc);
        return false;
    }
    started_ = true;
    return true;
}

}  // namespace wili::switch2
