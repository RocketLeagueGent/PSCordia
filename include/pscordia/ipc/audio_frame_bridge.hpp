#pragma once

#include "pscordia/core/thread_util.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace pscordia {

class Ps4Audio;

constexpr uint16_t kDefaultAudioBridgePort = 41909;
constexpr uint32_t kAudioPacketMagic = 0x50534155u;      // "PSAU"
constexpr uint32_t kAudioAckMagic = 0x5053414Bu;         // "PSAK" (accepted AudioOut progress)
constexpr uint32_t kAudioAckIdleMagic = 0x49415350u;     // "PSAI" (silence liveness only)
constexpr uint64_t kAudioAckLeaseTimeoutUs = 75000ULL;   // 75 ms internal lease (<=95 ms incl. daemon grain)
constexpr uint64_t kMaxAudioGrainAgeUs = 45000ULL;
constexpr int64_t kAudioAckLeaseTimeoutMs = 75;

/**
 * Localhost TCP relay for forwarding mixed 48 kHz stereo PCM grains from the
 * background daemon (PSCD00002) to the foreground UI process (PSCD00001) while
 * PSCD00001 owns Orbis audio focus.
 *
 * Lease-verified handoff: the UI client sends periodic PSAK playback heartbeat
 * ACKs (even during silence). If ACKs stop for >95 ms (e.g. PSCD00001 suspended
 * by Orbis OS when launching a game), AudioFrameServer revokes the client lease
 * and clears queued grains so pscordiad immediately resumes hardware AudioOut.
 */
class AudioFrameServer {
public:
    AudioFrameServer() = default;
    ~AudioFrameServer();

    AudioFrameServer(const AudioFrameServer&) = delete;
    AudioFrameServer& operator=(const AudioFrameServer&) = delete;

    using ClockUsFn = uint64_t (*)();

    bool start(uint16_t port = kDefaultAudioBridgePort);
    void stop();
    void setClockUs(ClockUsFn fn) { clockFn_.store(fn, std::memory_order_relaxed); }
    uint16_t boundPort() const { return port_.load(std::memory_order_relaxed); }

    bool hasClient() const;
    bool publishStereoGrain(const int16_t* stereoSamples, uint32_t frameCount);

private:
    struct AudioGrainPacket {
        uint32_t frameCount = 0;
        uint64_t enqueuedUs = 0;
        std::vector<int16_t> samples;
    };

    uint64_t nowUs() const;
    void runLoop();

    std::atomic<uint16_t> port_{kDefaultAudioBridgePort};
    std::atomic<ClockUsFn> clockFn_{nullptr};
    int listenFd_ = -1;  // Owned exclusively by worker_ once started; closed on exit of runLoop().
    std::atomic<bool> running_{false};
    std::atomic<bool> clientConnected_{false};
    std::atomic<bool> clientHandshakeOk_{false};
    std::atomic<uint64_t> lastClientAckUs_{0};
    LargeStackThread worker_;

    std::mutex queueMutex_;
    std::deque<AudioGrainPacket> queue_;
};

/**
 * Foreground UI TCP client that receives relayed 48 kHz stereo PCM grains from
 * pscordiad and pushes them into the foreground Ps4Audio instance while
 * reporting playbackHeartbeat() ACKs back to the server.
 */
class AudioFrameClient {
public:
    AudioFrameClient() = default;
    ~AudioFrameClient();

    AudioFrameClient(const AudioFrameClient&) = delete;
    AudioFrameClient& operator=(const AudioFrameClient&) = delete;

    void setActive(bool active, Ps4Audio* targetAudio, uint16_t port = kDefaultAudioBridgePort);
    bool isConnected() const { return connected_.load(std::memory_order_relaxed); }

private:
    void runLoop();

    std::atomic<bool> active_{false};
    std::atomic<bool> connected_{false};
    std::atomic<uint16_t> port_{kDefaultAudioBridgePort};
    std::atomic<Ps4Audio*> targetAudio_{nullptr};
    LargeStackThread worker_;
};

}  // namespace pscordia
