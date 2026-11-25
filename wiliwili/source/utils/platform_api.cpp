// See utils/platform_api.h: the calls that cross between the two halves. The
// proxy check is pure and compiled everywhere (the settings screen that opens
// the keyboard for it is not console specific); the network reset only exists on
// the console, which is the only caller.

#include "utils/platform_api.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#if defined(__SWITCH2__)
#include "api/bilibili/util/http.hpp"
#include "utils/event_helper.hpp"
#include "utils/perf_diagnostics.hpp"
#endif

namespace {

std::atomic<int> gViddecEnabled{0};

std::mutex& telemetryMutex() {
    static std::mutex m;
    return m;
}

std::string& activeDecoderStorage() {
    static std::string s = "software";
    return s;
}

std::string& activeTransferStorage() {
    static std::string s = "GLES3 FBO";
    return s;
}

}  // namespace

void wiliwili_set_viddec_enabled(int enabled) { gViddecEnabled.store(enabled ? 1 : 0, std::memory_order_relaxed); }

int wiliwili_viddec_enabled(void) { return gViddecEnabled.load(std::memory_order_relaxed); }

void wiliwili_report_viddec_telemetry(const char* decoderName, const char* transferMode) {
    std::lock_guard<std::mutex> lock(telemetryMutex());
    activeDecoderStorage()  = (decoderName && decoderName[0]) ? decoderName : "software";
    activeTransferStorage() = (transferMode && transferMode[0]) ? transferMode : "GLES3 FBO";
}

const char* wiliwili_active_decoder_name(void) {
    thread_local char buf[64]{};
    std::lock_guard<std::mutex> lock(telemetryMutex());
    std::snprintf(buf, sizeof(buf), "%s", activeDecoderStorage().c_str());
    return buf;
}

const char* wiliwili_active_transfer_mode(void) {
    thread_local char buf[64]{};
    std::lock_guard<std::mutex> lock(telemetryMutex());
    std::snprintf(buf, sizeof(buf), "%s", activeTransferStorage().c_str());
    return buf;
}

/* scheme://user:pass@host. The credentials sit between the scheme separator and
 * the first '@' in a URL that is not a bare host: that is the only part of the
 * string a keyboard should mask. */
int wiliwili_proxy_is_sensitive(const char* url) {
    if (url == nullptr) return 0;

    const char* scheme    = std::strstr(url, "://");
    const char* authority = scheme != nullptr ? scheme + 3 : url;
    const char* at        = std::strchr(authority, '@');
    if (at == nullptr) return 0;

    const char* colon = std::strchr(authority, ':');
    return colon != nullptr && colon < at;
}

#if defined(__SWITCH2__)
void wiliwili_network_reset(void) {
    bilibili::HTTP::resetDnsCache();
    APP_E->fire("SWITCH2_NETWORK_RECOVERED", nullptr);
}

void wiliwili_report_display_metrics(int refreshHz, int vrr, int outputW, int outputH, int renderW, int renderH,
                                     int docked) {
    wili::PerfDiagnostics::instance().setDisplayMetrics(refreshHz, vrr != 0, outputW, outputH, renderW, renderH,
                                                        docked != 0);
}
#else
void wiliwili_report_display_metrics(int, int, int, int, int, int, int) {}
#endif
