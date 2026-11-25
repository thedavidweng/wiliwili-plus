#pragma once

#include <switch.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "switch2_viddec_policy.hpp"

namespace wili::switch2 {

struct ViddecOpenParams {
    ViddecCodecKind codec = ViddecCodecKind::Unsupported;
    uint32_t width        = 0;
    uint32_t height       = 0;
    uint32_t frameRate    = 60;
    uint32_t inputFormat  = 3;
    uint64_t maxInputSize = 2 * 1024 * 1024;
    std::vector<uint8_t> codecConfig;
};

// Manages one Switch 2 libounce ViddecDecoder session, page-aligned transfer
// work memory, and a bounded NV12 ViddecImagePool with explicit GsvNativeSync
// producer synchronization.
class ViddecHardwareSession {
public:
    ViddecHardwareSession() = default;
    ~ViddecHardwareSession();

    ViddecHardwareSession(const ViddecHardwareSession&)            = delete;
    ViddecHardwareSession& operator=(const ViddecHardwareSession&) = delete;

    bool open(const ViddecOpenParams& params, std::string* errorOut = nullptr);
    void close();

    bool isOpen() const { return open_; }

    // Submits one packet (or end-of-stream marker when eos=true). Returns false on
    // fatal error; sets *outBusy=true when VIDDEC_RESULT_SUBMIT_BUSY was returned.
    bool submitPacket(const uint8_t* data, size_t size, int64_t tokenUs, bool eos, bool* outBusy = nullptr);

    // Polls or waits (when timeoutMs > 0) for the next decoded output slot.
    // Returns 1 when a frame is ready, 0 when EAGAIN (not yet complete), or -1 on error.
    int acquireReadyFrame(int timeoutMs, uint32_t* outSlot, ViddecOutputProperties* outProps);

    // Copies the acquired NV12 slot into caller-supplied planar Y + interleaved UV buffers.
    bool copyNv12To(uint32_t slot, uint8_t* dstY, size_t dstYPitch, uint8_t* dstUv, size_t dstUvPitch);

    // Returns the slot to the hardware decoder with an empty consumer dependency.
    bool releaseSlot(uint32_t slot);

    // Stops, drains pending slot queue, unregisters/flushes/re-registers slots, and restarts.
    bool flush();

    uint64_t submittedCount() const { return submittedCount_; }
    uint64_t emittedCount() const { return emittedCount_; }
    uint64_t lastCopyUs() const { return lastCopyUs_; }
    const char* tilingModeName() const { return tilingModeName_; }

private:
    bool registerAllSlots();
    void drainLocalSlotQueue();
    void unregisterAllSlots();
    void freeWorkMemorySafely();

    bool open_                = false;
    bool viddecInitHeld_      = false;
    bool gsvSyncOpened_       = false;
    bool started_             = false;
    bool hasPendingSlot_      = false;

    uint32_t width_           = 0;
    uint32_t height_          = 0;
    uint32_t poolCount_       = VIDDEC_MAX_IMAGES;
    const char* tilingModeName_ = "none";

    GsvSync sync_{};
    ViddecDecoder decoder_{};
    ViddecImagePool pool_{};

    void* workMem_            = nullptr;
    size_t workSize_          = 0;
    void* poolBacking_        = nullptr;
    size_t poolBackingSize_   = 0;

    uint32_t pendingSlot_     = 0;
    GsvNativeSync pendingProducer_{};

    uint64_t submittedCount_  = 0;
    uint64_t emittedCount_    = 0;
    uint64_t lastCopyUs_      = 0;
};

}  // namespace wili::switch2
