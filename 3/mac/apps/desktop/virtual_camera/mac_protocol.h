#pragma once
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <mach/mach_time.h>
#include <pthread.h>
namespace vtrpon::vcam {
constexpr uint32_t macMagic=0x5654434d, macVersion=3;
constexpr uint32_t width=1920, height=1080, stride=width*4, bytes=stride*height;
constexpr const char *deviceUid="BAC4B305-4C38-44BE-A1D3-DA855F14415D";
#ifndef VTRPON_MAC_CAMERA_EXTENSION_ID
#define VTRPON_MAC_CAMERA_EXTENSION_ID "com.pondashi.vtrpon3.development.CameraExtension"
#endif
constexpr const char *extensionId=VTRPON_MAC_CAMERA_EXTENSION_ID;
constexpr const char *senderId="com.pondashi.vtrpon3.camera-output";
// One launch owns one connection attempt. The host schedules all retries.
enum class SenderExit : int {
    Success=0, InvalidRequest=2, InvalidMapping=3, Resources=4,
    ExtensionUnavailable=5, StartFailed=6, Disconnected=7
};
inline bool resourceError(int error) {
    return error==ENOMEM || error==EAGAIN || error==EMFILE || error==ENFILE ||
           error==ENOSPC || error==ENOBUFS || error==EBUSY;
}
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free);
inline uint64_t nowNs() {
    static const auto scale=[] { mach_timebase_info_data_t v{}; mach_timebase_info(&v); return v; }();
    const auto t=mach_absolute_time();
    return (t/scale.denom)*scale.numer+(t%scale.denom)*scale.numer/scale.denom;
}
// Anonymous inherited mapping. Neither process ever waits for this mutex.
// A dead owner is handled by discarding the whole mapping on helper restart.
struct MacShared {
    uint32_t magic=macMagic, version=macVersion;
    pthread_mutex_t mutex{};
    std::atomic<uint32_t> enabled{1}, demand{0}, state{0};
    std::atomic<uint64_t> heartbeat{0}, sent{0}, dropped{0};
    std::atomic<uint64_t> sourceGeneration{1};
    uint64_t frameGeneration=0, sequence=0, publishedNs=0;
    alignas(64) unsigned char pixels[bytes]{};
};
}
