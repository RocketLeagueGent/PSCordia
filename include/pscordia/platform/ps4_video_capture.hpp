#pragma once

#include "pscordia/core/thread_util.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace pscordia {

enum class CaptureEndReason {
    Eof,
    Cancelled,
    Stalled,
    Error
};

using H264FrameCallback = std::function<void(const uint8_t* annexBData, size_t len, bool isKeyframe, uint64_t pts90k)>;
using CaptureErrorCallback = std::function<void(const std::string&)>;
using CaptureReadyCallback = std::function<void(const std::string& backend, int width, int height, int fps)>;
using CaptureEndedCallback = std::function<void(CaptureEndReason reason, const std::string& detail)>;

/**
 * Hardware/local H.264 screen capture for Discord Go Live on PS4:
 * 1) Native /system/common/lib/libSceAvcap.sprx (VCE hardware, RemotePlay profiles 17..20,
 *    configured with the requested fps; 30fps inside those profiles is unverified on hardware)
 * 2) Local/configured HTTP Annex-B H.264 stream (e.g. http://127.0.0.1:8080/video.h264)
 * 3) Local MPEG-TS H.264 stream on 127.0.0.1:5900 (auto-detected video PES PID)
 */
class Ps4VideoCapture {
public:
    Ps4VideoCapture() = default;
    ~Ps4VideoCapture();

    Ps4VideoCapture(const Ps4VideoCapture&) = delete;
    Ps4VideoCapture& operator=(const Ps4VideoCapture&) = delete;

    bool start(int width,
               int height,
               int fps,
               int bitrateKbps,
               H264FrameCallback cb,
               CaptureErrorCallback onError = nullptr,
               const std::string& externalSourceUrl = "",
               CaptureReadyCallback onReady = nullptr,
               CaptureEndedCallback onEnded = nullptr);
    void stop();
    void requestKeyframe();

    bool isRunning() const { return running_.load(std::memory_order_relaxed); }
    std::string backendName() const;

private:
    struct CaptureRunOutcome {
        bool announcedReady = false;
        CaptureEndReason reason = CaptureEndReason::Error;
        std::string detail;
    };

    void captureLoop();
    CaptureRunOutcome runAvcapBackend();
    CaptureRunOutcome runHttpAnnexBFallback();
    CaptureRunOutcome runMpegTsFallback(const std::string& host = "127.0.0.1", uint16_t port = 5900);

    int width_ = 1280;
    int height_ = 720;
    int fps_ = 60;
    int bitrateKbps_ = 4500;
    std::string externalSourceUrl_;
    H264FrameCallback callback_;
    CaptureErrorCallback errorCb_;
    CaptureReadyCallback readyCb_;
    CaptureEndedCallback endedCb_;

    std::atomic<bool> running_{false};
    std::atomic<bool> keyframeRequested_{true};
    mutable std::mutex lifecycleMutex_;
    mutable std::mutex metaMutex_;
    std::string backendName_;
    std::string lastAvcapError_;
    LargeStackThread worker_;
};

}  // namespace pscordia
