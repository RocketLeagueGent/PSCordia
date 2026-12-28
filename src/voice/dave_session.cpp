#include "pscordia/voice/dave_session.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>

#if PSCORDIA_ENABLE_DAVE
#include <dave/dave.h>
#endif

namespace pscordia {

namespace {

#if PSCORDIA_ENABLE_DAVE
void onDaveMlsFailure(const char* source, const char* reason, void* /*userData*/) {
    PSC_LOG_ERROR("DAVE", std::string(source ? source : "mls") + ": " + (reason ? reason : "unknown"));
}

void onDaveLogSink(DAVELoggingSeverity severity, const char* file, int line, const char* message) {
    if (severity != DAVE_LOGGING_SEVERITY_ERROR && severity != DAVE_LOGGING_SEVERITY_WARNING) {
        return;
    }

    static std::atomic<int64_t> windowStartMs{0};
    static std::atomic<int> windowCount{0};

    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t startMs = windowStartMs.load(std::memory_order_relaxed);
    if (nowMs < startMs || (nowMs - startMs) >= 2000) {
        windowStartMs.store(nowMs, std::memory_order_relaxed);
        windowCount.store(1, std::memory_order_relaxed);
    } else if (windowCount.fetch_add(1, std::memory_order_relaxed) >= 6) {
        return;
    }

    if (severity == DAVE_LOGGING_SEVERITY_ERROR) {
        PSC_LOG_ERROR("DAVE", std::string(file ? file : "dave") + ":" + std::to_string(line) + " " + (message ? message : ""));
    } else {
        PSC_LOG_WARN("DAVE", std::string(file ? file : "dave") + ":" + std::to_string(line) + " " + (message ? message : ""));
    }
}
#endif

}  // namespace

DaveSession::~DaveSession() {
    shutdown();
}

bool DaveSession::isCompiledWithDave() {
#if PSCORDIA_ENABLE_DAVE
    return true;
#else
    return false;
#endif
}

uint16_t DaveSession::maxProtocolVersion() {
#if PSCORDIA_ENABLE_DAVE
    return daveMaxSupportedProtocolVersion();
#else
    return 0;
#endif
}

bool DaveSession::init(uint16_t protocolVersion,
                       uint64_t channelId,
                       const std::string& selfUserId,
                       uint32_t selfSsrc) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::vector<std::string> prevUsers = recognizedUsers_;
    const std::vector<uint8_t> prevExtSender = externalSender_;
    shutdownLocked();
    protocolVersion_.store(protocolVersion, std::memory_order_relaxed);
    channelId_ = channelId;
    selfUserId_ = selfUserId;
    selfSsrc_ = selfSsrc;
    recognizedUsers_ = prevUsers;
    externalSender_ = prevExtSender;
    if (!selfUserId_.empty() &&
        std::find(recognizedUsers_.begin(), recognizedUsers_.end(), selfUserId_) == recognizedUsers_.end()) {
        recognizedUsers_.push_back(selfUserId_);
    }

    if (protocolVersion == 0) {
        passthroughAuthorized_.store(true, std::memory_order_relaxed);
        active_.store(false, std::memory_order_relaxed);
        return false;
    }

#if PSCORDIA_ENABLE_DAVE
    daveSetLogSinkCallback(&onDaveLogSink);
    DAVESessionHandle sess = daveSessionCreate(nullptr, nullptr, &onDaveMlsFailure, this);
    if (!sess) {
        failed_.store(true, std::memory_order_relaxed);
        PSC_LOG_ERROR("DAVE", "daveSessionCreate failed");
        return false;
    }
    session_ = sess;
    daveSessionInit(sess, protocolVersion, channelId, selfUserId_.c_str());
    if (!externalSender_.empty()) {
        daveSessionSetExternalSender(sess, externalSender_.data(), externalSender_.size());
    }
    for (const auto& uid : recognizedUsers_) {
        if (!uid.empty()) {
            daveSessionAddRecognizedUser(sess, uid.c_str());
        }
    }

    DAVEEncryptorHandle enc = daveEncryptorCreate();
    if (!enc) {
        PSC_LOG_ERROR("DAVE", "daveEncryptorCreate failed");
        shutdownLocked();
        failed_.store(true, std::memory_order_relaxed);
        return false;
    }
    encryptor_ = enc;
    daveEncryptorAssignSsrcToCodec(enc, selfSsrc_, DAVE_CODEC_OPUS);
    if (selfVideoSsrc_ != 0) {
        daveEncryptorAssignSsrcToCodec(enc, selfVideoSsrc_, static_cast<DAVECodec>(selfVideoCodec_));
    }
    daveEncryptorSetPassthroughMode(enc, false);

    initialized_.store(true, std::memory_order_relaxed);
    passthroughAuthorized_.store(false, std::memory_order_relaxed);
    active_.store(true, std::memory_order_relaxed);
    failed_.store(false, std::memory_order_relaxed);
    PSC_LOG_INFO("DAVE", "DAVE session initialized (v" + std::to_string(protocolVersion) + ")");
    return true;
#else
    (void)channelId;
    failed_.store(true, std::memory_order_relaxed);
    PSC_LOG_ERROR("DAVE", "Server negotiated DAVE v" + std::to_string(protocolVersion) +
                          " but binary was built without PSCORDIA_ENABLE_DAVE; failing closed");
    return false;
#endif
}

void DaveSession::destroyRatchetHandle(void*& handle) {
#if PSCORDIA_ENABLE_DAVE
    if (handle) {
        daveKeyRatchetDestroy(static_cast<DAVEKeyRatchetHandle>(handle));
        handle = nullptr;
    }
#else
    handle = nullptr;
#endif
}

void DaveSession::clearPendingTransitionsLocked() {
    for (auto& kv : pendingTransitions_) {
        destroyRatchetHandle(kv.second.txRatchet);
    }
    pendingTransitions_.clear();
}

void DaveSession::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++groupGeneration_;
    encryptorReady_.store(false, std::memory_order_relaxed);
    clearPendingTransitionsLocked();
#if PSCORDIA_ENABLE_DAVE
    if (session_) {
        auto sess = static_cast<DAVESessionHandle>(session_);
        daveSessionReset(sess);
        const uint16_t ver = protocolVersion_.load(std::memory_order_relaxed);
        if (ver > 0 && channelId_ != 0 && !selfUserId_.empty()) {
            daveSessionInit(sess, ver, channelId_, selfUserId_.c_str());
            if (!externalSender_.empty()) {
                daveSessionSetExternalSender(sess, externalSender_.data(), externalSender_.size());
            }
            for (const auto& uid : recognizedUsers_) {
                if (!uid.empty()) {
                    daveSessionAddRecognizedUser(sess, uid.c_str());
                }
            }
            failed_.store(false, std::memory_order_relaxed);
        }
    }
#endif
}

void DaveSession::setPassthrough(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (encryptor_) {
        daveEncryptorSetPassthroughMode(static_cast<DAVEEncryptorHandle>(encryptor_), enabled);
    }
    for (auto& kv : decryptors_) {
        if (kv.second) {
            daveDecryptorTransitionToPassthroughMode(static_cast<DAVEDecryptorHandle>(kv.second), enabled);
        }
    }
#endif
    passthroughAuthorized_.store(enabled, std::memory_order_relaxed);
    active_.store(!enabled && initialized_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    PSC_LOG_INFO("DAVE", std::string("DAVE passthrough=") + (enabled ? "1" : "0"));
}

void DaveSession::prepareProtocolTransition(uint16_t transitionId, uint16_t protocolVersion) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& entry = pendingTransitions_[transitionId];
    entry.generation = groupGeneration_;
    entry.hasProtocolVersion = true;
    entry.protocolVersion = protocolVersion;
#if PSCORDIA_ENABLE_DAVE
    if (protocolVersion == 0) {
        // Prepare RX immediately for downgrade; defer TX passthrough until OP 22 (unless tid == 0).
        for (auto& kv : decryptors_) {
            if (kv.second) {
                daveDecryptorTransitionToPassthroughMode(static_cast<DAVEDecryptorHandle>(kv.second), true);
            }
        }
        if (transitionId == 0) {
            if (encryptor_) {
                daveEncryptorSetPassthroughMode(static_cast<DAVEEncryptorHandle>(encryptor_), true);
            }
            passthroughAuthorized_.store(true, std::memory_order_relaxed);
            active_.store(false, std::memory_order_relaxed);
            pendingTransitions_.erase(transitionId);
        }
    } else if (transitionId == 0) {
        if (encryptor_) {
            daveEncryptorSetPassthroughMode(static_cast<DAVEEncryptorHandle>(encryptor_), false);
        }
        for (auto& kv : decryptors_) {
            if (kv.second) {
                daveDecryptorTransitionToPassthroughMode(static_cast<DAVEDecryptorHandle>(kv.second), false);
            }
        }
        passthroughAuthorized_.store(false, std::memory_order_relaxed);
        protocolVersion_.store(protocolVersion, std::memory_order_relaxed);
        active_.store(initialized_.load(std::memory_order_relaxed) &&
                      encryptorReady_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        pendingTransitions_.erase(transitionId);
    }
#else
    if (transitionId == 0) {
        passthroughAuthorized_.store(protocolVersion == 0, std::memory_order_relaxed);
        active_.store(false, std::memory_order_relaxed);
        pendingTransitions_.erase(transitionId);
    }
#endif
}

DaveTransitionResult DaveSession::executeTransition(uint16_t transitionId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = pendingTransitions_.find(transitionId);
    if (it == pendingTransitions_.end()) {
        return DaveTransitionResult::IgnoredStale;
    }
    PendingTransition entry = it->second;
    pendingTransitions_.erase(it);
    if (entry.generation != groupGeneration_) {
        destroyRatchetHandle(entry.txRatchet);
        return DaveTransitionResult::IgnoredStale;
    }

    bool applied = false;
    if (entry.hasProtocolVersion) {
        const bool toPassthrough = (entry.protocolVersion == 0);
#if PSCORDIA_ENABLE_DAVE
        if (encryptor_) {
            daveEncryptorSetPassthroughMode(static_cast<DAVEEncryptorHandle>(encryptor_), toPassthrough);
        }
        for (auto& kv : decryptors_) {
            if (kv.second) {
                daveDecryptorTransitionToPassthroughMode(static_cast<DAVEDecryptorHandle>(kv.second), toPassthrough);
            }
        }
#endif
        passthroughAuthorized_.store(toPassthrough, std::memory_order_relaxed);
        if (!toPassthrough) {
            protocolVersion_.store(entry.protocolVersion, std::memory_order_relaxed);
        }
        active_.store(!toPassthrough && initialized_.load(std::memory_order_relaxed) &&
                      encryptorReady_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        applied = true;
    }

    if (entry.hasTxRatchet) {
        void* ratchet = entry.txRatchet;
        entry.txRatchet = nullptr;
        if (!installSelfTxRatchetLocked(ratchet)) {
            return DaveTransitionResult::InstallFailed;
        }
        applied = true;
    }

    return applied ? DaveTransitionResult::Applied : DaveTransitionResult::IgnoredStale;
}

void DaveSession::markFailed() {
    std::lock_guard<std::mutex> lock(mutex_);
    failed_.store(true, std::memory_order_relaxed);
    encryptorReady_.store(false, std::memory_order_relaxed);
    active_.store(false, std::memory_order_relaxed);
    passthroughAuthorized_.store(false, std::memory_order_relaxed);
}

void DaveSession::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    shutdownLocked();
}

void DaveSession::shutdownLocked() {
#if PSCORDIA_ENABLE_DAVE
    for (auto& kv : decryptors_) {
        if (kv.second) {
            daveDecryptorDestroy(static_cast<DAVEDecryptorHandle>(kv.second));
        }
    }
    decryptors_.clear();

    if (encryptor_) {
        daveEncryptorDestroy(static_cast<DAVEEncryptorHandle>(encryptor_));
        encryptor_ = nullptr;
    }
    if (session_) {
        daveSessionDestroy(static_cast<DAVESessionHandle>(session_));
        session_ = nullptr;
    }
#endif
    recognizedUsers_.clear();
    externalSender_.clear();
    clearPendingTransitionsLocked();
    ++groupGeneration_;
    encryptFailLogCount_ = 0;
    initialized_.store(false, std::memory_order_relaxed);
    active_.store(false, std::memory_order_relaxed);
    passthroughAuthorized_.store(false, std::memory_order_relaxed);
    encryptorReady_.store(false, std::memory_order_relaxed);
    failed_.store(false, std::memory_order_relaxed);
    protocolVersion_.store(0, std::memory_order_relaxed);
}

bool DaveSession::isReadyToEncrypt() const {
    if (failed_.load(std::memory_order_relaxed)) {
        return false;
    }
    if (passthroughAuthorized_.load(std::memory_order_relaxed)) {
        return true;
    }
    return initialized_.load(std::memory_order_relaxed) &&
           encryptorReady_.load(std::memory_order_relaxed);
}

bool DaveSession::hasExternalSender() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !externalSender_.empty();
}

void DaveSession::setExternalSender(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (data && len > 0) {
        externalSender_.assign(data, data + len);
    }
#if PSCORDIA_ENABLE_DAVE
    if (session_ && data && len > 0) {
        daveSessionSetExternalSender(static_cast<DAVESessionHandle>(session_), data, len);
    }
#endif
}

void DaveSession::addRecognizedUser(const std::string& userId) {
    if (userId.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::find(recognizedUsers_.begin(), recognizedUsers_.end(), userId) == recognizedUsers_.end()) {
        recognizedUsers_.push_back(userId);
    }
#if PSCORDIA_ENABLE_DAVE
    if (session_) {
        daveSessionAddRecognizedUser(static_cast<DAVESessionHandle>(session_), userId.c_str());
    }
#endif
}

void DaveSession::removeRecognizedUser(const std::string& userId) {
    std::lock_guard<std::mutex> lock(mutex_);
    recognizedUsers_.erase(
        std::remove(recognizedUsers_.begin(), recognizedUsers_.end(), userId),
        recognizedUsers_.end());
#if PSCORDIA_ENABLE_DAVE
    if (session_) {
        daveSessionRemoveRecognizedUser(static_cast<DAVESessionHandle>(session_), userId.c_str());
    }
    auto it = decryptors_.find(userId);
    if (it != decryptors_.end()) {
        if (it->second) {
            daveDecryptorDestroy(static_cast<DAVEDecryptorHandle>(it->second));
        }
        decryptors_.erase(it);
    }
#endif
}

std::vector<uint8_t> DaveSession::getMarshalledKeyPackage() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint8_t> out;
#if PSCORDIA_ENABLE_DAVE
    if (!session_) {
        return out;
    }
    uint8_t* ptr = nullptr;
    size_t len = 0;
    daveSessionGetMarshalledKeyPackage(static_cast<DAVESessionHandle>(session_), &ptr, &len);
    if (ptr && len > 0) {
        out.assign(ptr, ptr + len);
        daveFree(ptr);
    }
#endif
    return out;
}

std::vector<uint8_t> DaveSession::processProposals(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint8_t> out;
#if PSCORDIA_ENABLE_DAVE
    if (!session_ || !data || len == 0) {
        return out;
    }
    uint8_t* cwPtr = nullptr;
    size_t cwLen = 0;
    daveSessionProcessProposals(static_cast<DAVESessionHandle>(session_), data, len, &cwPtr, &cwLen);
    if (cwPtr && cwLen > 0) {
        out.assign(cwPtr, cwPtr + cwLen);
        daveFree(cwPtr);
    }
#else
    (void)data;
    (void)len;
#endif
    return out;
}

DaveCommitStatus DaveSession::processCommit(uint16_t transitionId, const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (!session_ || !data || len == 0) {
        return DaveCommitStatus::Failed;
    }
    auto sess = static_cast<DAVESessionHandle>(session_);
    DAVECommitResultHandle res = daveSessionProcessCommit(sess, data, len);
    if (!res) {
        return DaveCommitStatus::Failed;
    }
    const bool failed = daveCommitResultIsFailed(res);
    const bool ignored = daveCommitResultIsIgnored(res);
    if (!failed && !ignored) {
        uint64_t* ids = nullptr;
        size_t idCount = 0;
        daveCommitResultGetRosterMemberIds(res, &ids, &idCount);
        if (ids && idCount > 0) {
            for (size_t i = 0; i < idCount; ++i) {
                const std::string uid = std::to_string(ids[i]);
                if (std::find(recognizedUsers_.begin(), recognizedUsers_.end(), uid) == recognizedUsers_.end()) {
                    recognizedUsers_.push_back(uid);
                }
                daveSessionAddRecognizedUser(sess, uid.c_str());
            }
            daveFree(ids);
        }
    }
    daveCommitResultDestroy(res);
    if (failed) {
        return DaveCommitStatus::Failed;
    }
    if (ignored) {
        return DaveCommitStatus::Ignored;
    }
    refreshRxKeyRatchetsLocked();
    DAVEKeyRatchetHandle captured = selfUserId_.empty()
        ? nullptr
        : daveSessionGetKeyRatchet(sess, selfUserId_.c_str());
    if (!captured) {
        return DaveCommitStatus::Failed;
    }
    if (transitionId == 0) {
        auto it0 = pendingTransitions_.find(0);
        if (it0 != pendingTransitions_.end()) {
            destroyRatchetHandle(it0->second.txRatchet);
            pendingTransitions_.erase(it0);
        }
        if (!installSelfTxRatchetLocked(captured)) {
            return DaveCommitStatus::Failed;
        }
    } else {
        auto& entry = pendingTransitions_[transitionId];
        destroyRatchetHandle(entry.txRatchet);
        entry.generation = groupGeneration_;
        entry.hasTxRatchet = true;
        entry.txRatchet = captured;
    }
    return DaveCommitStatus::Applied;
#else
    (void)transitionId;
    (void)data;
    (void)len;
    return DaveCommitStatus::Failed;
#endif
}

bool DaveSession::processWelcome(uint16_t transitionId, const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (!session_ || !data || len == 0) {
        return false;
    }
    auto sess = static_cast<DAVESessionHandle>(session_);
    DAVEWelcomeResultHandle res = daveSessionProcessWelcome(sess, data, len);
    if (!res) {
        return false;
    }
    uint64_t* ids = nullptr;
    size_t idCount = 0;
    daveWelcomeResultGetRosterMemberIds(res, &ids, &idCount);
    if (ids && idCount > 0) {
        for (size_t i = 0; i < idCount; ++i) {
            const std::string uid = std::to_string(ids[i]);
            if (std::find(recognizedUsers_.begin(), recognizedUsers_.end(), uid) == recognizedUsers_.end()) {
                recognizedUsers_.push_back(uid);
            }
            daveSessionAddRecognizedUser(sess, uid.c_str());
        }
        daveFree(ids);
    }
    daveWelcomeResultDestroy(res);
    refreshRxKeyRatchetsLocked();
    DAVEKeyRatchetHandle captured = selfUserId_.empty()
        ? nullptr
        : daveSessionGetKeyRatchet(sess, selfUserId_.c_str());
    if (!captured) {
        return false;
    }
    if (transitionId == 0) {
        auto it0 = pendingTransitions_.find(0);
        if (it0 != pendingTransitions_.end()) {
            destroyRatchetHandle(it0->second.txRatchet);
            pendingTransitions_.erase(it0);
        }
        if (!installSelfTxRatchetLocked(captured)) {
            return false;
        }
    } else {
        auto& entry = pendingTransitions_[transitionId];
        destroyRatchetHandle(entry.txRatchet);
        entry.generation = groupGeneration_;
        entry.hasTxRatchet = true;
        entry.txRatchet = captured;
    }
    return true;
#else
    (void)transitionId;
    (void)data;
    (void)len;
    return false;
#endif
}

bool DaveSession::installSelfTxRatchetLocked(void* explicitRatchet) {
#if PSCORDIA_ENABLE_DAVE
    void* ownedRatchet = explicitRatchet;
    if (!session_ || !encryptor_ || selfUserId_.empty()) {
        destroyRatchetHandle(ownedRatchet);
        return false;
    }
    if (!ownedRatchet) {
        auto sess = static_cast<DAVESessionHandle>(session_);
        ownedRatchet = daveSessionGetKeyRatchet(sess, selfUserId_.c_str());
        if (!ownedRatchet) {
            return false;
        }
    }
    auto enc = static_cast<DAVEEncryptorHandle>(encryptor_);
    daveEncryptorSetKeyRatchet(enc, static_cast<DAVEKeyRatchetHandle>(ownedRatchet));
    destroyRatchetHandle(ownedRatchet);
    // Installing a positive-epoch TX ratchet restores encrypted mode after downgrade (A4).
    daveEncryptorSetPassthroughMode(enc, false);
    for (auto& kv : decryptors_) {
        if (kv.second) {
            daveDecryptorTransitionToPassthroughMode(static_cast<DAVEDecryptorHandle>(kv.second), false);
        }
    }
    passthroughAuthorized_.store(false, std::memory_order_relaxed);
    encryptorReady_.store(true, std::memory_order_relaxed);
    active_.store(initialized_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return true;
#else
    destroyRatchetHandle(explicitRatchet);
    return false;
#endif
}

void DaveSession::refreshRxKeyRatchetsLocked() {
#if PSCORDIA_ENABLE_DAVE
    if (!session_) {
        return;
    }
    auto sess = static_cast<DAVESessionHandle>(session_);
    for (const auto& uid : recognizedUsers_) {
        if (uid == selfUserId_) {
            continue;
        }
        DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(sess, uid.c_str());
        if (!r) {
            continue;
        }
        DAVEDecryptorHandle dec = nullptr;
        auto it = decryptors_.find(uid);
        if (it == decryptors_.end()) {
            dec = daveDecryptorCreate();
            daveDecryptorTransitionToPassthroughMode(dec, passthroughAuthorized_.load(std::memory_order_relaxed));
            decryptors_[uid] = dec;
        } else {
            dec = static_cast<DAVEDecryptorHandle>(it->second);
        }
        daveDecryptorTransitionToKeyRatchet(dec, r);
        daveKeyRatchetDestroy(r);
    }
#endif
}

void DaveSession::assignVideoSsrc(uint32_t videoSsrc, int codecId) {
    std::lock_guard<std::mutex> lock(mutex_);
    selfVideoSsrc_ = videoSsrc;
    selfVideoCodec_ = codecId;
#if PSCORDIA_ENABLE_DAVE
    if (encryptor_ && videoSsrc != 0) {
        daveEncryptorAssignSsrcToCodec(
            static_cast<DAVEEncryptorHandle>(encryptor_),
            videoSsrc,
            static_cast<DAVECodec>(codecId));
    }
#else
    (void)videoSsrc;
    (void)codecId;
#endif
}

bool DaveSession::encryptOpusFrame(uint32_t ssrc,
                                   const uint8_t* opusIn,
                                   size_t opusLen,
                                   std::vector<uint8_t>& outFrame) {
    return encryptMediaFrame(0 /* DAVE_MEDIA_TYPE_AUDIO */, ssrc, opusIn, opusLen, outFrame);
}

bool DaveSession::encryptVideoFrame(uint32_t ssrc,
                                    const uint8_t* videoIn,
                                    size_t videoLen,
                                    std::vector<uint8_t>& outFrame) {
    return encryptMediaFrame(1 /* DAVE_MEDIA_TYPE_VIDEO */, ssrc, videoIn, videoLen, outFrame);
}

bool DaveSession::encryptMediaFrame(int mediaType,
                                    uint32_t ssrc,
                                    const uint8_t* inData,
                                    size_t inLen,
                                    std::vector<uint8_t>& outFrame) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inData || inLen == 0 || failed_.load(std::memory_order_relaxed)) {
        return false;
    }
    if (passthroughAuthorized_.load(std::memory_order_relaxed)) {
#if PSCORDIA_ENABLE_DAVE
        if (!encryptor_) {
            outFrame.assign(inData, inData + inLen);
            return true;
        }
#else
        outFrame.assign(inData, inData + inLen);
        return true;
#endif
    } else {
        // Fail-closed: never emit plaintext when DAVE E2EE is required (C3).
        if (!initialized_.load(std::memory_order_relaxed) ||
            !encryptorReady_.load(std::memory_order_relaxed)) {
            return false;
        }
    }

#if PSCORDIA_ENABLE_DAVE
    if (!encryptor_) {
        return passthroughAuthorized_.load(std::memory_order_relaxed);
    }
    auto enc = static_cast<DAVEEncryptorHandle>(encryptor_);
    const DAVEMediaType mt = (mediaType == 1) ? DAVE_MEDIA_TYPE_VIDEO : DAVE_MEDIA_TYPE_AUDIO;
    const size_t maxOut = daveEncryptorGetMaxCiphertextByteSize(enc, mt, inLen);
    outFrame.resize(maxOut);
    size_t written = 0;
    const DAVEEncryptorResultCode rc = daveEncryptorEncrypt(
        enc, mt, ssrc, inData, inLen, outFrame.data(), outFrame.size(), &written);
    if (rc == DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS) {
        outFrame.resize(written);
        return true;
    }
    if (encryptFailLogCount_ < 5) {
        ++encryptFailLogCount_;
        PSC_LOG_WARN("DAVE", "daveEncryptorEncrypt failed mt=" + std::to_string(mediaType) +
                     " ssrc=" + std::to_string(ssrc) +
                     " rc=" + std::to_string(static_cast<int>(rc)) +
                     " inLen=" + std::to_string(inLen));
    }
    return false;
#else
    (void)mediaType;
    (void)ssrc;
    return false;
#endif
}

bool DaveSession::decryptOpusFrame(const std::string& senderUserId,
                                   const uint8_t* daveIn,
                                   size_t daveLen,
                                   std::vector<uint8_t>& outOpus) {
    return decryptMediaFrame(0 /* DAVE_MEDIA_TYPE_AUDIO */, senderUserId, daveIn, daveLen, outOpus);
}

bool DaveSession::decryptVideoFrame(const std::string& senderUserId,
                                    const uint8_t* daveIn,
                                    size_t daveLen,
                                    std::vector<uint8_t>& outVideo) {
    return decryptMediaFrame(1 /* DAVE_MEDIA_TYPE_VIDEO */, senderUserId, daveIn, daveLen, outVideo);
}

bool DaveSession::decryptMediaFrame(int mediaType,
                                    const std::string& senderUserId,
                                    const uint8_t* daveIn,
                                    size_t daveLen,
                                    std::vector<uint8_t>& outPlain) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!daveIn || daveLen == 0) {
        return false;
    }
    if (passthroughAuthorized_.load(std::memory_order_relaxed)) {
#if PSCORDIA_ENABLE_DAVE
        if (!decryptors_.empty() && !senderUserId.empty()) {
            auto it = decryptors_.find(senderUserId);
            if (it != decryptors_.end() && it->second) {
                // Keep decrypting in-flight encrypted frames during downgrade transition window (A4).
                auto dec = static_cast<DAVEDecryptorHandle>(it->second);
                const DAVEMediaType mt = (mediaType == 1) ? DAVE_MEDIA_TYPE_VIDEO : DAVE_MEDIA_TYPE_AUDIO;
                const size_t maxPlain = daveDecryptorGetMaxPlaintextByteSize(dec, mt, daveLen);
                outPlain.resize(maxPlain);
                size_t written = 0;
                const DAVEDecryptorResultCode rc = daveDecryptorDecrypt(
                    dec, mt, daveIn, daveLen, outPlain.data(), outPlain.size(), &written);
                if (rc == DAVE_DECRYPTOR_RESULT_CODE_SUCCESS) {
                    outPlain.resize(written);
                    return true;
                }
                return false;
            }
        }
#endif
        outPlain.assign(daveIn, daveIn + daveLen);
        return true;
    }
    if (failed_.load(std::memory_order_relaxed) || !initialized_.load(std::memory_order_relaxed)) {
        return false;
    }
#if PSCORDIA_ENABLE_DAVE
    const DAVEMediaType mt = (mediaType == 1) ? DAVE_MEDIA_TYPE_VIDEO : DAVE_MEDIA_TYPE_AUDIO;
    auto tryDecryptWith = [&](DAVEDecryptorHandle dec) -> bool {
        if (!dec) {
            return false;
        }
        const size_t maxPlain = daveDecryptorGetMaxPlaintextByteSize(dec, mt, daveLen);
        outPlain.resize(maxPlain);
        size_t written = 0;
        const DAVEDecryptorResultCode rc = daveDecryptorDecrypt(
            dec, mt, daveIn, daveLen, outPlain.data(), outPlain.size(), &written);
        if (rc == DAVE_DECRYPTOR_RESULT_CODE_SUCCESS) {
            outPlain.resize(written);
            return true;
        }
        return false;
    };

    if (!senderUserId.empty()) {
        auto it = decryptors_.find(senderUserId);
        DAVEDecryptorHandle dec = (it != decryptors_.end()) ? static_cast<DAVEDecryptorHandle>(it->second) : nullptr;
        if (!dec && session_) {
            auto sess = static_cast<DAVESessionHandle>(session_);
            daveSessionAddRecognizedUser(sess, senderUserId.c_str());
            DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(sess, senderUserId.c_str());
            if (r) {
                dec = daveDecryptorCreate();
                daveDecryptorTransitionToPassthroughMode(dec, false);
                daveDecryptorTransitionToKeyRatchet(dec, r);
                daveKeyRatchetDestroy(r);
                decryptors_[senderUserId] = dec;
                PSC_LOG_INFO("DAVE", "Created lazy decryptor for user " + senderUserId);
            }
        }
        return tryDecryptWith(dec);
    }

    for (const auto& kv : decryptors_) {
        if (tryDecryptWith(static_cast<DAVEDecryptorHandle>(kv.second))) {
            return true;
        }
    }
    return false;
#else
    (void)mediaType;
    (void)senderUserId;
    return false;
#endif
}

}  // namespace pscordia
