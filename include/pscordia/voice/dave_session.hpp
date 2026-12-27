#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pscordia {

enum class DaveCommitStatus {
    Applied,
    Ignored,
    Failed
};

enum class DaveTransitionResult {
    Applied,
    IgnoredStale,
    InstallFailed
};

/**
 * RAII wrapper over discord/libdave (dave.h) for Voice/Stream E2EE (MLS).
 *
 * Fail-closed security model (C3):
 * - passthroughAuthorized_ is ONLY true when the server explicitly negotiates
 *   or transitions to protocol_version == 0.
 * - Whenever DAVE is required (protocol_version > 0), encrypt* fails closed
 *   unless session_, encryptor_, and the active TX key ratchet are all valid.
 *
 * Spec-compliant epoch transitions (A4):
 * - OP 29/30 refresh RX decryptor key ratchets immediately, while non-zero
 *   transition_id TX ratchet swaps wait until OP 22 ExecuteTransition.
 */
class DaveSession {
public:
    DaveSession() = default;
    ~DaveSession();

    DaveSession(const DaveSession&) = delete;
    DaveSession& operator=(const DaveSession&) = delete;

    static bool isCompiledWithDave();
    static uint16_t maxProtocolVersion();

    bool init(uint16_t protocolVersion, uint64_t channelId, const std::string& selfUserId, uint32_t selfSsrc);
    void reset();
    void setPassthrough(bool enabled);
    void prepareProtocolTransition(uint16_t transitionId, uint16_t protocolVersion);
    DaveTransitionResult executeTransition(uint16_t transitionId);
    void markFailed();
    void shutdown();

    bool isInitialized() const { return initialized_.load(std::memory_order_relaxed); }
    bool isActive() const { return active_.load(std::memory_order_relaxed); }
    bool isPassthroughAuthorized() const { return passthroughAuthorized_.load(std::memory_order_relaxed); }
    bool hasFailed() const { return failed_.load(std::memory_order_relaxed); }
    bool isReadyToEncrypt() const;
    bool hasExternalSender() const;
    uint16_t protocolVersion() const { return protocolVersion_.load(std::memory_order_relaxed); }

    void setExternalSender(const uint8_t* data, size_t len);
    void addRecognizedUser(const std::string& userId);
    void removeRecognizedUser(const std::string& userId);

    std::vector<uint8_t> getMarshalledKeyPackage();
    std::vector<uint8_t> processProposals(const uint8_t* data, size_t len);
    DaveCommitStatus processCommit(uint16_t transitionId, const uint8_t* data, size_t len);
    bool processWelcome(uint16_t transitionId, const uint8_t* data, size_t len);

    bool encryptOpusFrame(uint32_t ssrc,
                          const uint8_t* opusIn,
                          size_t opusLen,
                          std::vector<uint8_t>& outFrame);

    bool decryptOpusFrame(const std::string& senderUserId,
                          const uint8_t* daveIn,
                          size_t daveLen,
                          std::vector<uint8_t>& outOpus);

    void assignVideoSsrc(uint32_t videoSsrc, int codecId /* 2=VP8, 4=H264 */);
    bool encryptVideoFrame(uint32_t ssrc,
                           const uint8_t* videoIn,
                           size_t videoLen,
                           std::vector<uint8_t>& outFrame);
    bool decryptVideoFrame(const std::string& senderUserId,
                           const uint8_t* daveIn,
                           size_t daveLen,
                           std::vector<uint8_t>& outVideo);

private:
    void shutdownLocked();
    void destroyRatchetHandle(void*& handle);
    void clearPendingTransitionsLocked();
    void refreshRxKeyRatchetsLocked();
    bool installSelfTxRatchetLocked(void* explicitRatchet = nullptr);
    bool encryptMediaFrame(int mediaType,
                           uint32_t ssrc,
                           const uint8_t* inData,
                           size_t inLen,
                           std::vector<uint8_t>& outFrame);
    bool decryptMediaFrame(int mediaType,
                           const std::string& senderUserId,
                           const uint8_t* daveIn,
                           size_t daveLen,
                           std::vector<uint8_t>& outPlain);

    mutable std::mutex mutex_;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> passthroughAuthorized_{false};
    std::atomic<bool> encryptorReady_{false};
    std::atomic<bool> failed_{false};
    std::atomic<uint16_t> protocolVersion_{0};
    struct PendingTransition {
        uint64_t generation = 0;
        bool hasProtocolVersion = false;
        uint16_t protocolVersion = 0;
        bool hasTxRatchet = false;
        void* txRatchet = nullptr;
    };

    uint64_t groupGeneration_ = 0;
    uint64_t channelId_ = 0;
    uint32_t selfSsrc_ = 0;
    uint32_t selfVideoSsrc_ = 0;
    int selfVideoCodec_ = 4;
    uint32_t encryptFailLogCount_ = 0;
    std::unordered_map<uint16_t, PendingTransition> pendingTransitions_;
    std::string selfUserId_;
    std::vector<std::string> recognizedUsers_;
    std::vector<uint8_t> externalSender_;

#if PSCORDIA_ENABLE_DAVE
    void* session_ = nullptr;
    void* encryptor_ = nullptr;
    std::unordered_map<std::string, void*> decryptors_;
#endif
};

}  // namespace pscordia
