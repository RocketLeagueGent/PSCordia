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
constexpr uint32_t kAudioPacketMagic = 0x50534155u;  // "PSAU"

/**
 * Localhost TCP relay for forwarding mixed 48 kHz stereo PCM grains from the
 * background daemon (PSCD00002) to the foreground UI process (PSCD00001) while
 * PSCD00001 owns Orbis audio focus.
 *
 * When PSCD00001 is suspended by Orbis OS (e.g., when a game launches), the
 * socket stalls/closes and AudioFrameServer drops the client within ~100 ms so
 * pscordiad immediately resumes direct hardware AudioOut playback.
 */
class AudioFrameServer {
public:
    AudioFrameServer() = default;
    ~AudioFrameServer();

    AudioFrameServer(const AudioFrameServer&) = delete;
    AudioFrameServer& operator=(const AudioFrameServer&) = delete;

    bool start(uint16_t port = kDefaultAudioBridgePort);
    void stop();

    bool hasClient() const { return clientConnected_.load(std::memory_order_relaxed); }
    bool publishStereoGrain(const int16_t* stereoSamples, uint32_t frameCount);

private:
    struct AudioGrainPacket {
        uint32_t frameCount = 0;
        std::vector<int16_t> samples;
    };

    void runLoop();

    uint16_t port_ = kDefaultAudioBridgePort;
    int listenFd_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<bool> clientConnected_{false};
    LargeStackThread worker_;

    std::mutex queueMutex_;
    std::deque<AudioGrainPacket> queue_;
};

/**
 * Foreground UI TCP client that receives relayed 48 kHz stereo PCM grains from
 * pscordiad and pushes them into the foreground Ps4Audio instance.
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
