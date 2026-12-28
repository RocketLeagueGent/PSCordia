#pragma once

#include "pscordia/core/config.hpp"
#include "pscordia/core/thread_util.hpp"
#include "pscordia/discord/models.hpp"
#include "pscordia/discord/tls_websocket.hpp"
#include "pscordia/platform/ps4_audio.hpp"
#include "pscordia/voice/dave_session.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pscordia {

struct VoiceCallbacks {
    std::function<void(VoiceStatus, bool daveActive)> onStatus;
    std::function<void(const std::vector<VoiceSpeaker>&)> onSpeakersChanged;
};

/**
 * Motor VoIP completo para Discord Voice Gateway v8:
 * - Handshake WebSocket + DAVE E2EE (opcodes 21-31 vía DaveSession)
 * - Descubrimiento IP UDP (74 bytes)
 * - Transporte RTP + libsodium (aead_xchacha20_poly1305_rtpsize)
 * - Códec Opus 48 kHz / 20 ms bidireccional conectado a Ps4Audio
 */
class VoiceEngine {
public:
    VoiceEngine(const AppConfig& config, Ps4Audio& audio);
    ~VoiceEngine();

    VoiceEngine(const VoiceEngine&) = delete;
    VoiceEngine& operator=(const VoiceEngine&) = delete;

    void setCallbacks(VoiceCallbacks callbacks);
    void clearCallbacks();
    void updateConfig(const AppConfig& config);

    void onVoiceStateUpdate(const std::string& guildId,
                            const std::string& channelId,
                            const std::string& selfUserId,
                            const std::string& sessionId);
    void onVoiceServerUpdate(const std::string& guildId,
                             const std::string& endpoint,
                             const std::string& token);

    void disconnect();
    void shutdownSilent();

    VoiceStatus status() const { return status_.load(std::memory_order_relaxed); }
    bool isDaveActive() const { return daveActive_.load(std::memory_order_relaxed); }
    bool isSelfSpeaking() const { return selfSpeaking_.load(std::memory_order_relaxed); }
    std::string activeGuildId() const;
    std::string activeChannelId() const;
    std::vector<VoiceSpeaker> speakers() const;

    void setUserVolume(const std::string& userId, int volumePercent);
    void setUserLocalMute(const std::string& userId, bool muted);
    int getUserVolume(const std::string& userId) const;
    bool isUserLocalMuted(const std::string& userId) const;
    float currentRxRms() const { return rxRms_.load(std::memory_order_relaxed); }

private:
    friend struct VoiceEngineTestAccess;

    enum class HandshakePhase {
        Idle,
        Identified,
        ReadySentSelect,
        SessionReady
    };

    enum class KeyPackageState {
        Unsent,
        Sent,
        Confirmed
    };

    bool tryStartIfReadyLocked(uint64_t& outStartedGen);
    void stopThreadsLocked();
    void gatewayLoop(uint64_t gen);
    void mediaLoop();
    void notifyStatus(VoiceStatus st, bool daveAct);
    void notifySpeakers(const std::vector<VoiceSpeaker>& spk);

    void handleVoiceText(const std::string& rawJson, uint64_t gen);
    void handleVoiceBinary(const std::vector<uint8_t>& bin, uint64_t gen);
    bool performUdpDiscovery(const std::string& serverIp,
                             uint16_t serverPort,
                             uint32_t ssrc,
                             std::string& outExternalIp,
                             uint16_t& outExternalPort);
    bool sendDaveKeyPackage();
    bool sendReadyForTransition(uint16_t transitionId);
    bool sendInvalidCommitWelcome(uint16_t transitionId);
    void sendSpeaking(bool speaking);
    void enqueueVoiceText(const std::string& jsonText);
    void flushVoiceText();

    bool encryptAndSendAudio(const uint8_t* opusData, size_t opusLen);
    void receiveAndDecodeUdp();
    void mixAndPushPlaybackTick(int64_t nowMs);
    void clearSpeakerStreams();

    struct SpeakerJitterStream {
        void* decoder = nullptr;  // OpusDecoder*
        std::deque<std::array<int16_t, Ps4Audio::kOpusFrameSamples * 2>> frames;
        bool primed = false;
        int consecutiveMisses = 0;
        uint16_t lastRtpSeq = 0;
        bool hasLastSeq = false;
        int64_t lastPacketMs = 0;
        int64_t lastAudibleMs = 0;
    };

    AppConfig config_;
    Ps4Audio& audio_;
    mutable std::mutex lifecycleMutex_;
    std::mutex cbMutex_;
    VoiceCallbacks callbacks_;
    std::atomic<uint64_t> sessionGen_{0};
    HandshakePhase phase_ = HandshakePhase::Idle;
    std::string selectedTransportMode_;

    mutable std::mutex stateMutex_;
    std::string guildId_;
    std::string channelId_;
    std::string selfUserId_;
    std::string sessionId_;
    std::string endpoint_;
    std::string voiceToken_;

    std::atomic<VoiceStatus> status_{VoiceStatus::Disconnected};
    std::atomic<bool> daveActive_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> udpReady_{false};

    TlsWebSocket vws_;
    DaveSession dave_;
    LargeStackThread gwThread_;
    LargeStackThread mediaThread_;

    int udpSock_ = -1;
    uint32_t selfSsrc_ = 0;
    std::string serverIp_;
    uint16_t serverPort_ = 0;
    uint8_t secretKey_[32] {};
    uint32_t aeadNonceCounter_ = 0;
    uint16_t rtpSeq_ = 0;
    uint32_t rtpTimestamp_ = 0;
    int heartbeatIntervalMs_ = 13750;
    int64_t voiceSeq_ = -1;
    uint16_t pendingTransitionId_ = 0;
    uint16_t pendingTransitionVersion_ = 0;
    int mlsInvalidCount_ = 0;
    bool useAes256Gcm_ = false;

    void* opusEnc_ = nullptr;
    std::unordered_map<uint32_t, SpeakerJitterStream> speakerStreams_;
    std::unordered_map<uint32_t, std::string> ssrcToUser_;
    std::unordered_map<std::string, VoiceSpeaker> speakers_;
    std::unordered_map<std::string, int64_t> lastSpeakingEventMs_;
    std::unordered_map<std::string, int> userVolumes_;
    std::unordered_map<std::string, bool> userLocalMuted_;
    std::atomic<float> rxRms_{0.0f};
    std::atomic<float> vadThreshold_{0.022f};
    std::atomic<bool> selfSpeaking_{false};

    std::mutex voiceTxMutex_;
    std::deque<std::string> voiceTxQueue_;
    KeyPackageState kpState_ = KeyPackageState::Unsent;
    uint64_t rxDecodedCount_ = 0;
    uint64_t rxAeadFailCount_ = 0;
    uint64_t rxDaveFailCount_ = 0;
};

}  // namespace pscordia
