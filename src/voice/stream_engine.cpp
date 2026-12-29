#include "pscordia/voice/stream_engine.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/platform/ps4_random.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <mbedtls/gcm.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <opus/opus.h>
#include <sodium.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace pscordia {

namespace {

constexpr uint8_t kPtOpus = 120;
constexpr uint8_t kPtH264 = 101;
constexpr uint8_t kPtH264Rtx = 102;
constexpr uint8_t kPtVp8 = 103;
constexpr uint8_t kPtVp8Rtx = 104;
constexpr size_t kMaxRtpPayload = 1150;
constexpr size_t kMaxPendingVideoFrames = 6;
constexpr size_t kMaxPendingFrameBytes = 384u * 1024u;
constexpr size_t kMaxPendingPacketsPerFrame = 512u;
constexpr size_t kMaxPendingVideoBytes = 1024u * 1024u;

uint16_t readBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t readBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void writeBe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

void writeBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

uint64_t nowStreamUs() {
#ifdef __PS4__
    struct timespec ts {};
    if (clock_gettime(4 /* FreeBSD/Orbis CLOCK_MONOTONIC */, &ts) == 0) {
        return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
               static_cast<uint64_t>(ts.tv_nsec / 1000L);
    }
#endif
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

int64_t nowStreamMs() {
    return static_cast<int64_t>(nowStreamUs() / 1000ULL);
}

uint64_t parseStreamSnowflake(const std::string& s) {
    if (s.empty()) {
        return 0;
    }
    return std::strtoull(s.c_str(), nullptr, 10);
}

bool encryptAes256GcmRtp(const uint8_t key[32],
                        const uint8_t nonce12[12],
                        const uint8_t* aad,
                        size_t aadLen,
                        const uint8_t* plain,
                        size_t plainLen,
                        uint8_t* cipherOut,
                        uint8_t tagOut[16]) {
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_crypt_and_tag(
            &ctx, MBEDTLS_GCM_ENCRYPT, plainLen, nonce12, 12, aad, aadLen, plain, cipherOut, 16, tagOut);
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
}

bool decryptAes256GcmRtp(const uint8_t key[32],
                        const uint8_t nonce12[12],
                        const uint8_t* aad,
                        size_t aadLen,
                        const uint8_t* cipher,
                        size_t cipherLen,
                        const uint8_t tag[16],
                        uint8_t* plainOut) {
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_auth_decrypt(
            &ctx, cipherLen, nonce12, 12, aad, aadLen, tag, 16, cipher, plainOut);
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
}

bool parseStreamStrictUint16(const nlohmann::json& obj, const char* key, uint16_t& out) {
    if (!obj.contains(key)) {
        return false;
    }
    const auto& v = obj[key];
    if (v.is_boolean() || !v.is_number_integer()) {
        return false;
    }
    if (v.is_number_unsigned()) {
        const uint64_t n = v.get<uint64_t>();
        if (n > 65535ULL) {
            return false;
        }
        out = static_cast<uint16_t>(n);
        return true;
    }
    const int64_t n = v.get<int64_t>();
    if (n < 0 || n > 65535) {
        return false;
    }
    out = static_cast<uint16_t>(n);
    return true;
}

bool parseStreamStrictUint32(const nlohmann::json& obj, const char* key, uint32_t& out) {
    if (!obj.contains(key)) {
        return false;
    }
    const auto& v = obj[key];
    if (v.is_boolean() || !v.is_number_integer()) {
        return false;
    }
    if (v.is_number_unsigned()) {
        const uint64_t n = v.get<uint64_t>();
        if (n > 0xFFFFFFFFULL) {
            return false;
        }
        out = static_cast<uint32_t>(n);
        return true;
    }
    const int64_t n = v.get<int64_t>();
    if (n < 0 || n > 0xFFFFFFFFLL) {
        return false;
    }
    out = static_cast<uint32_t>(n);
    return true;
}

bool parseStreamStrictPort(const nlohmann::json& obj, const char* key, uint16_t& out) {
    if (!parseStreamStrictUint16(obj, key, out)) {
        return false;
    }
    return out >= 1;
}

bool parseStreamStrictString(const nlohmann::json& obj, const char* key, std::string& out) {
    if (!obj.contains(key) || !obj[key].is_string()) {
        return false;
    }
    out = obj[key].get<std::string>();
    return true;
}

bool parseStreamStrictInt(const nlohmann::json& obj, const char* key, int& out) {
    if (!obj.contains(key)) {
        return false;
    }
    const auto& v = obj[key];
    if (v.is_boolean() || !v.is_number_integer()) {
        return false;
    }
    const int64_t n = v.get<int64_t>();
    if (n < -2147483648LL || n > 2147483647LL) {
        return false;
    }
    out = static_cast<int>(n);
    return true;
}

std::string selectSupportedTransportMode(const nlohmann::json& readyData, bool& outUseAes256Gcm) {
    if (!readyData.contains("modes") || !readyData["modes"].is_array()) {
        return {};
    }
    bool hasXChaCha = false;
    bool hasAesGcm = false;
    for (const auto& m : readyData["modes"]) {
        if (!m.is_string()) {
            continue;
        }
        const std::string ms = m.get<std::string>();
        if (ms == "aead_xchacha20_poly1305_rtpsize") {
            hasXChaCha = true;
        } else if (ms == "aead_aes256_gcm_rtpsize") {
            hasAesGcm = true;
        }
    }
    if (hasAesGcm) {
        outUseAes256Gcm = true;
        return "aead_aes256_gcm_rtpsize";
    }
    if (hasXChaCha) {
        outUseAes256Gcm = false;
        return "aead_xchacha20_poly1305_rtpsize";
    }
    return {};
}

bool extractValidatedStreamSecretKey(const nlohmann::json& d, uint8_t outKey[32]) {
    if (!d.contains("secret_key") || !d["secret_key"].is_array() || d["secret_key"].size() != 32) {
        return false;
    }
    for (size_t i = 0; i < 32; ++i) {
        const auto& el = d["secret_key"][i];
        if (el.is_boolean() || !el.is_number_integer()) {
            return false;
        }
        const int64_t v = el.get<int64_t>();
        if (v < 0 || v > 255) {
            return false;
        }
        outKey[i] = static_cast<uint8_t>(v);
    }
    return true;
}

std::string extractChannelIdFromStreamKey(const std::string& streamKey) {
    // DM call format: call:channel_id:user_id
    if (streamKey.rfind("call:", 0) == 0) {
        const size_t p1 = 5;
        const size_t p2 = streamKey.find(':', p1);
        return (p2 == std::string::npos) ? streamKey.substr(p1) : streamKey.substr(p1, p2 - p1);
    }
    // Guild format: type:guild_id:channel_id:user_id
    const size_t p1 = streamKey.find(':');
    if (p1 == std::string::npos) {
        return "";
    }
    const size_t p2 = streamKey.find(':', p1 + 1);
    if (p2 == std::string::npos) {
        return "";
    }
    const size_t p3 = streamKey.find(':', p2 + 1);
    if (p3 == std::string::npos) {
        return streamKey.substr(p2 + 1);
    }
    return streamKey.substr(p2 + 1, p3 - (p2 + 1));
}

uint64_t computeStreamDaveGroupId(const std::string& rtcServerId,
                                  const std::string& rtcChannelId,
                                  const std::string& streamKey) {
    // Discord stream RTC sessions derive the DAVE/MLS group ID from rtc_server_id - 1.
    const uint64_t rtcNum = parseStreamSnowflake(rtcServerId);
    if (rtcNum > 0) {
        return rtcNum - 1ULL;
    }
    if (!rtcChannelId.empty()) {
        const uint64_t cidNum = parseStreamSnowflake(rtcChannelId);
        if (cidNum > 0) {
            return cidNum;
        }
    }
    return parseStreamSnowflake(extractChannelIdFromStreamKey(streamKey));
}

}  // namespace

StreamEngine::StreamEngine(const AppConfig& config, Ps4Audio& audio, VideoFrameServer& videoServer)
    : config_(config), audio_(audio), videoServer_(videoServer) {
    initPs4Crypto();
}

StreamEngine::~StreamEngine() {
    clearCallbacks();
    shutdownSilent();
}

void StreamEngine::setStatusCallback(StatusCallback cb) {
    std::lock_guard<std::mutex> lock(cbMutex_);
    statusCb_ = std::move(cb);
}

void StreamEngine::setErrorCallback(std::function<void(const std::string&)> cb) {
    std::lock_guard<std::mutex> lock(cbMutex_);
    errorCb_ = std::move(cb);
}

void StreamEngine::clearCallbacks() {
    std::lock_guard<std::mutex> lock(cbMutex_);
    statusCb_ = nullptr;
    errorCb_ = nullptr;
}

void StreamEngine::updateConfig(const AppConfig& config) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    config_ = config;
}

std::string StreamEngine::activeStreamKey() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return streamKey_;
}

std::string StreamEngine::activeStreamLabel() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return streamLabel_;
}

void StreamEngine::notifyStatus(StreamStatus st) {
    status_.store(st, std::memory_order_relaxed);
    StatusCallback cb;
    std::string skey;
    std::string slabel;
    {
        std::lock_guard<std::mutex> lock(cbMutex_);
        cb = statusCb_;
    }
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        skey = streamKey_;
        slabel = streamLabel_;
    }
    if (cb) {
        cb(st, skey, slabel);
    }
}

void StreamEngine::beginWatch(const std::string& streamKey,
                              const std::string& label,
                              const std::string& selfUserId,
                              const std::string& voiceSessionId,
                              const std::string& streamerUserId) {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    stopThreads();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        mode_ = Mode::Watching;
        streamKey_ = streamKey;
        streamLabel_ = label.empty() ? streamerUserId : label;
        selfUserId_ = selfUserId;
        voiceSessionId_ = voiceSessionId;
        streamerUserId_ = streamerUserId;
        rtcServerId_.clear();
        rtcChannelId_.clear();
        endpoint_.clear();
        streamToken_.clear();
    }
    notifyStatus(StreamStatus::Connecting);
}

void StreamEngine::beginBroadcast(const std::string& streamKey,
                                  const std::string& selfUserId,
                                  const std::string& voiceSessionId) {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    stopThreads();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        int w = 1280, h = 720, fps = 30, kbps = 4500;
        resolveStreamQualityParams(config_.stream.quality, w, h, fps, kbps);
        mode_ = Mode::Broadcasting;
        streamKey_ = streamKey;
        streamLabel_ = "PS4 " + std::to_string(h) + "p" + std::to_string(fps);
        selfUserId_ = selfUserId;
        voiceSessionId_ = voiceSessionId;
        streamerUserId_ = selfUserId;
        rtcServerId_.clear();
        rtcChannelId_.clear();
        endpoint_.clear();
        streamToken_.clear();
    }
    notifyStatus(StreamStatus::Connecting);
}

void StreamEngine::onStreamCreate(const std::string& streamKey,
                                  const std::string& rtcServerId,
                                  const std::string& rtcChannelId) {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    if (!running_.load(std::memory_order_acquire) && gwThread_.joinable()) {
        stopThreads();
    }
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (mode_ == Mode::None || (!streamKey_.empty() && streamKey_ != streamKey)) {
        return;
    }
    streamKey_ = streamKey;
    rtcServerId_ = rtcServerId;
    rtcChannelId_ = rtcChannelId;
    tryStartIfReadyLocked();
}

void StreamEngine::onStreamServerUpdate(const std::string& streamKey,
                                        const std::string& endpoint,
                                        const std::string& token) {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    if (!running_.load(std::memory_order_acquire) && gwThread_.joinable()) {
        stopThreads();
    }
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (mode_ == Mode::None || (!streamKey_.empty() && streamKey_ != streamKey)) {
        return;
    }
    streamKey_ = streamKey;
    endpoint_ = endpoint;
    streamToken_ = token;
    tryStartIfReadyLocked();
}

void StreamEngine::tryStartIfReadyLocked() {
    if (running_.load(std::memory_order_acquire) || mode_ == Mode::None || gwThread_.joinable()) {
        return;
    }
    if (rtcServerId_.empty() || endpoint_.empty() || streamToken_.empty() ||
        voiceSessionId_.empty() || selfUserId_.empty()) {
        return;
    }
    const uint64_t gen = sessionGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    running_.store(true, std::memory_order_release);
    if (!gwThread_.start([this, gen]() { gatewayLoop(gen); })) {
        running_.store(false, std::memory_order_release);
        status_.store(StreamStatus::Error, std::memory_order_relaxed);
    }
}

void StreamEngine::shutdownSilent() {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    sessionGen_.fetch_add(1, std::memory_order_acq_rel);
    stopThreads();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        mode_ = Mode::None;
        streamKey_.clear();
        streamLabel_.clear();
        streamerUserId_.clear();
        rtcServerId_.clear();
        rtcChannelId_.clear();
        endpoint_.clear();
        streamToken_.clear();
    }
    status_.store(StreamStatus::Idle, std::memory_order_relaxed);
}

void StreamEngine::stop() {
    {
        std::lock_guard<std::mutex> life(lifecycleMutex_);
        sessionGen_.fetch_add(1, std::memory_order_acq_rel);
        stopThreads();
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            mode_ = Mode::None;
            streamKey_.clear();
            streamLabel_.clear();
            streamerUserId_.clear();
            rtcServerId_.clear();
            rtcChannelId_.clear();
            endpoint_.clear();
            streamToken_.clear();
        }
    }
    if (status_.load() != StreamStatus::Idle) {
        notifyStatus(StreamStatus::Idle);
    }
}

void StreamEngine::stopThreads() {
    running_.store(false);
    udpReady_.store(false);
    capture_.stop();
    sws_.requestStop();

    if (gwThread_.joinable()) {
        gwThread_.join();
    }
    if (mediaThread_.joinable()) {
        mediaThread_.join();
    }
    sws_.close(1000);
    {
        std::lock_guard<std::mutex> txLock(streamTxMutex_);
        streamTxQueue_.clear();
    }

    if (udpSock_ >= 0) {
        close(udpSock_);
        udpSock_ = -1;
    }

    if (opusDec_) {
        opus_decoder_destroy(static_cast<OpusDecoder*>(opusDec_));
        opusDec_ = nullptr;
    }

    {
        std::lock_guard<std::mutex> rlk(rtxMutex_);
        for (auto& slot : rtxRing_) {
            slot.valid = false;
            slot.payload.clear();
        }
    }

    pendingFrames_.clear();
    frameAssembly_.clear();
    assemblyHasTs_ = false;
    hasForwardedKeyframe_ = false;
    rxVideoDiagCount_ = 0;
    rxVideoDropCount_ = 0;
    pliSentCount_ = 0;
    txVideoDaveFailCount_ = 0;
    txUdpDropCount_.store(0, std::memory_order_relaxed);
    txVideoPacketCount_.store(0, std::memory_order_relaxed);
    txVideoOctetCount_.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> slk(txSrMutex_);
        txSrAnchor_ = TxSrAnchor{};
    }
    remoteVideoSsrc_.store(0, std::memory_order_relaxed);
    remoteRtxSsrc_.store(0, std::memory_order_relaxed);
    pliRequested_.store(false, std::memory_order_relaxed);
    pliTargetSsrc_.store(0, std::memory_order_relaxed);
    resetRxWindow(0);
    lastFirSeqByPair_.clear();
    hasLastCompletedSeq_ = false;
    lastCompletedSeq_ = 0;
    lastNackSentMs_ = 0;
    lastRxPliHandledMs_ = 0;
    kpState_ = KeyPackageState::Unsent;
    phase_ = HandshakePhase::Idle;
    selectedTransportMode_.clear();
    needKeyframeOnDaveReady_.store(false, std::memory_order_relaxed);
    captureReadyPending_.store(false, std::memory_order_relaxed);
    captureFailedPending_.store(false, std::memory_order_relaxed);
    captureEofPending_.store(false, std::memory_order_relaxed);
    loggedDaveWait_ = false;
    daveWaitStartMs_ = 0;
    lastSrSentMs_ = 0;
    lastKeyframeRefreshMs_ = 0;
    pendingDaveTransitionVer_ = -1;
    mlsInvalidCount_ = 0;
    useAes256Gcm_ = false;
    dave_.shutdown();
}

void StreamEngine::requestPliFromGateway(uint32_t mediaSsrc) {
    if (mediaSsrc == 0) {
        return;
    }
    pliTargetSsrc_.store(mediaSsrc, std::memory_order_release);
    pliRequested_.store(true, std::memory_order_release);
}

void StreamEngine::markVideoTsDropped(uint32_t ts) {
    if (isVideoTsDropped(ts)) {
        return;
    }
    if (droppedVideoTs_.size() >= 16) {
        droppedVideoTs_.pop_front();
    }
    droppedVideoTs_.push_back(ts);
}

bool StreamEngine::isVideoTsDropped(uint32_t ts) const {
    for (uint32_t dts : droppedVideoTs_) {
        if (dts == ts) {
            return true;
        }
    }
    return false;
}

void StreamEngine::resetRxWindow(uint32_t ssrc) {
    rxWindowSsrc_ = ssrc;
    rxWindowInit_ = false;
    rxHighestSeq_ = 0;
    rxSeenBitmap_.fill(false);
    droppedVideoTs_.clear();
    needKeyframeAfterLoss_ = false;
    hasLastCompletedSeq_ = false;
    lastCompletedSeq_ = 0;
    pendingFrames_.clear();
}

void StreamEngine::markRxSeqSeen(uint16_t seq) {
    if (!rxWindowInit_) {
        rxWindowInit_ = true;
        rxHighestSeq_ = seq;
        rxSeenBitmap_.fill(false);
        rxSeenBitmap_[seq & 0xFFu] = true;
        return;
    }
    const int16_t diff = static_cast<int16_t>(seq - rxHighestSeq_);
    if (diff > 0) {
        if (diff >= 256) {
            rxSeenBitmap_.fill(false);
        } else {
            for (int16_t step = 1; step <= diff; ++step) {
                const uint16_t s = static_cast<uint16_t>(rxHighestSeq_ + static_cast<uint16_t>(step));
                rxSeenBitmap_[s & 0xFFu] = false;
            }
        }
        rxHighestSeq_ = seq;
        rxSeenBitmap_[seq & 0xFFu] = true;
    } else if (diff > -256) {
        rxSeenBitmap_[seq & 0xFFu] = true;
    }
}

bool StreamEngine::isRxSeqSeen(uint16_t seq) const {
    if (!rxWindowInit_) {
        return false;
    }
    const int16_t diff = static_cast<int16_t>(rxHighestSeq_ - seq);
    if (diff < 0 || diff >= 256) {
        return false;
    }
    return rxSeenBitmap_[seq & 0xFFu];
}

void StreamEngine::gatewayLoop(uint64_t gen) {
    std::string ep;
    bool verifyTls = true;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        ep = endpoint_;
        verifyTls = config_.verifyTls;
    }

    const std::string wssUrl = "wss://" + ep + "/?v=8";
    std::string err;
    const std::string caPath = resolveCaBundlePath();
    if (!sws_.connect(wssUrl, caPath, verifyTls, "PSCordia/0.1", err)) {
        PSC_LOG_ERROR("STREAM", "Stream WS connect failed: " + err);
        if (sessionGen_.load(std::memory_order_acquire) == gen) {
            notifyStatus(StreamStatus::Error);
        }
        running_.store(false);
        return;
    }

    phase_ = HandshakePhase::Idle;
    selectedTransportMode_.clear();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        nlohmann::json ident = {
            {"op", 0},
            {"d", {
                {"server_id", rtcServerId_},
                {"user_id", selfUserId_},
                {"session_id", voiceSessionId_},
                {"token", streamToken_},
                {"video", true},
                {"streams", nlohmann::json::array({{
                    {"type", "screen"},
                    {"rid", "100"},
                    {"quality", 100}
                }})},
                {"max_dave_protocol_version", DaveSession::maxProtocolVersion()}
            }}
        };
        if (sws_.sendText(ident.dump())) {
            phase_ = HandshakePhase::Identified;
        }
        PSC_LOG_INFO("STREAM", "Sent Stream OP 0 Identify rtc_server_id=" + rtcServerId_);
    }

    remoteVideoSsrc_.store(0, std::memory_order_relaxed);
    remoteRtxSsrc_.store(0, std::memory_order_relaxed);
    hasLastCompletedSeq_ = false;
    lastCompletedSeq_ = 0;
    lastNackSentMs_ = 0;
    lastRxPliHandledMs_ = 0;
    kpState_ = KeyPackageState::Unsent;
    {
        std::lock_guard<std::mutex> txLock(streamTxMutex_);
        streamTxQueue_.clear();
    }
    decodedVideoFrames_ = 0;
    rxVideoDaveFailCount_ = 0;
    rxVideoDiagCount_ = 0;
    rxVideoDropCount_ = 0;
    pliSentCount_ = 0;
    hasForwardedKeyframe_ = false;
    pendingFrames_.clear();
    sentVideoFrames_ = 0;
    txVideoDaveFailCount_ = 0;
    captureReadyPending_.store(false, std::memory_order_relaxed);
    captureFailedPending_.store(false, std::memory_order_relaxed);
    captureEofPending_.store(false, std::memory_order_relaxed);
    loggedDaveWait_ = false;
    daveWaitStartMs_ = 0;
    pendingDaveTransitionVer_ = -1;
    mlsInvalidCount_ = 0;
    useAes256Gcm_ = false;
    lastDecodedFrameMs_ = 0;
    lastPliSentMs_ = 0;

    int64_t lastHbMs = nowStreamMs();

    bool endedWithCaptureError = false;
    while (running_.load(std::memory_order_relaxed) && sws_.isConnected()) {
        flushStreamText();
        // Prioritize terminal capture states over pending Ready (A7).
        if (captureFailedPending_.exchange(false, std::memory_order_acq_rel)) {
            captureReadyPending_.store(false, std::memory_order_release);
            endedWithCaptureError = true;
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(StreamStatus::Error);
            }
            sws_.requestStop();
            break;
        }
        if (captureEofPending_.exchange(false, std::memory_order_acq_rel)) {
            captureReadyPending_.store(false, std::memory_order_release);
            nlohmann::json offOp = {
                {"op", 12},
                {"d", {
                    {"audio_ssrc", selfSsrc_},
                    {"video_ssrc", 0},
                    {"rtx_ssrc", 0},
                    {"streams", nlohmann::json::array({{
                        {"type", "video"},
                        {"rid", "100"},
                        {"ssrc", videoSsrc_},
                        {"rtx_ssrc", rtxSsrc_},
                        {"active", false},
                        {"quality", 100}
                    }})}
                }}
            };
            sws_.sendText(offOp.dump());
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(StreamStatus::Idle);
            }
            sws_.requestStop();
            break;
        }
        if (captureReadyPending_.exchange(false, std::memory_order_acq_rel)) {
            int capW = 1280, capH = 720, capFps = 30, capBitrateKbps = 4500;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                capW = activeCapW_;
                capH = activeCapH_;
                capFps = activeCapFps_;
                capBitrateKbps = activeCapBitrateKbps_;
            }
            nlohmann::json vidOp = {
                {"op", 12},
                {"d", {
                    {"audio_ssrc", selfSsrc_},
                    {"video_ssrc", videoSsrc_},
                    {"rtx_ssrc", rtxSsrc_},
                    {"video_codec", "H264"},
                    {"streams", nlohmann::json::array({{
                        {"type", "video"},
                        {"rid", "100"},
                        {"ssrc", videoSsrc_},
                        {"rtx_ssrc", rtxSsrc_},
                        {"active", true},
                        {"quality", 100},
                        {"max_resolution", {{"type", "fixed"}, {"width", capW}, {"height", capH}}},
                        {"max_framerate", capFps},
                        {"max_bitrate", capBitrateKbps * 1000}
                    }})}
                }}
            };
            if (!sws_.sendText(vidOp.dump())) {
                PSC_LOG_ERROR("STREAM", "Failed sending Stream OP 12 video active=true");
                endedWithCaptureError = true;
                if (sessionGen_.load(std::memory_order_acquire) == gen) {
                    notifyStatus(StreamStatus::Error);
                }
                sws_.requestStop();
                break;
            }
            if (captureFailedPending_.load(std::memory_order_acquire) ||
                captureEofPending_.load(std::memory_order_acquire)) {
                continue;
            }
            capture_.requestKeyframe();
            PSC_LOG_INFO("STREAM", "Sent Stream OP 12 video active=true " +
                         std::to_string(capW) + "x" + std::to_string(capH) + "@" + std::to_string(capFps) +
                         " bitrate=" + std::to_string(capBitrateKbps) + "kbps");
            notifyStatus(StreamStatus::Broadcasting);
        }

        WsFrame frame;
        const int rc = sws_.pollFrame(frame, 20);
        if (rc > 0) {
            if (frame.opcode == WsOpcode::Text) {
                const std::string txt(frame.payload.begin(), frame.payload.end());
                handleStreamText(txt, gen);
            } else if (frame.opcode == WsOpcode::Binary) {
                handleStreamBinary(frame.payload, gen);
            }
        } else if (rc < 0) {
            PSC_LOG_WARN("STREAM", "Stream WS closed code=" + std::to_string(frame.closeCode));
            break;
        }

        const int64_t nowMs = nowStreamMs();
        if (nowMs < lastHbMs) {
            lastHbMs = nowMs;
        } else if ((nowMs - lastHbMs) >= heartbeatIntervalMs_) {
            const uint64_t wallMs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            nlohmann::json hb = {
                {"op", 3},
                {"d", {{"t", wallMs}, {"seq_ack", voiceSeq_}}}
            };
            sws_.sendText(hb.dump());
            lastHbMs = nowMs;
        }
    }

    running_.store(false);
    udpReady_.store(false);
    capture_.stop();
    sws_.close(1000);
    if (!endedWithCaptureError &&
        sessionGen_.load(std::memory_order_acquire) == gen &&
        status_.load(std::memory_order_relaxed) != StreamStatus::Idle &&
        status_.load(std::memory_order_relaxed) != StreamStatus::Error) {
        notifyStatus(StreamStatus::Idle);
    }
}

void StreamEngine::handleStreamText(const std::string& rawJson, uint64_t gen) {
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(rawJson);
    } catch (...) {
        return;
    }

    try {
    if (!j.is_object()) {
        return;
    }
    if (j.contains("seq") && j["seq"].is_number_integer() && !j["seq"].is_boolean()) {
        voiceSeq_ = j["seq"].get<int64_t>();
    }

    int op = -1;
    if (!parseStreamStrictInt(j, "op", op)) {
        return;
    }
    const auto& d = j.contains("d") ? j["d"] : nlohmann::json::object();

    auto failClosed = [&]() {
        dave_.markFailed();
        udpReady_.store(false);
        if (sessionGen_.load(std::memory_order_acquire) == gen) {
            notifyStatus(StreamStatus::Error);
        }
        sws_.requestStop();
    };

    if (op == 8) {
        int hbMs = 13750;
        if (d.is_object() && parseStreamStrictInt(d, "heartbeat_interval", hbMs) && hbMs >= 1000) {
            heartbeatIntervalMs_ = hbMs;
        }
    } else if (op == 2) {  // Ready
        if (phase_ != HandshakePhase::Identified || !d.is_object()) {
            PSC_LOG_WARN("STREAM", "Ignoring out-of-phase or malformed Stream OP 2 Ready");
            return;
        }
        uint32_t newSsrc = 0;
        std::string newIp;
        uint16_t newPort = 0;
        bool newUseAes = false;
        const std::string chosenMode = selectSupportedTransportMode(d, newUseAes);
        if (!parseStreamStrictUint32(d, "ssrc", newSsrc) || newSsrc == 0 ||
            !parseStreamStrictString(d, "ip", newIp) || newIp.empty() ||
            !parseStreamStrictPort(d, "port", newPort) ||
            chosenMode.empty()) {
            PSC_LOG_ERROR("STREAM", "Invalid Stream OP 2 Ready fields or unsupported AEAD mode");
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(StreamStatus::Error);
            }
            sws_.requestStop();
            return;
        }

        selfSsrc_ = newSsrc;
        videoSsrc_ = selfSsrc_ + 1;
        rtxSsrc_ = selfSsrc_ + 2;
        videoRtpSeq_ = static_cast<uint16_t>(randombytes_uniform(60000) + 1);
        rtxRtpSeq_ = static_cast<uint16_t>(randombytes_uniform(60000) + 1);
        serverIp_ = newIp;
        serverPort_ = newPort;
        useAes256Gcm_ = newUseAes;

        std::string extIp;
        uint16_t extPort = 0;
        if (!performUdpDiscovery(serverIp_, serverPort_, selfSsrc_, extIp, extPort)) {
            PSC_LOG_ERROR("STREAM", "Stream UDP discovery failed; aborting stream handshake (M8)");
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(StreamStatus::Error);
            }
            sws_.requestStop();
            return;
        }

        nlohmann::json sel = {
            {"op", 1},
            {"d", {
                {"protocol", "udp"},
                {"data", {
                    {"address", extIp},
                    {"port", extPort},
                    {"mode", chosenMode}
                }},
                {"codecs", nlohmann::json::array({
                    {{"name", "opus"}, {"type", "audio"}, {"priority", 1000}, {"payload_type", kPtOpus}},
                    {{"name", "H264"}, {"type", "video"}, {"priority", 1000}, {"payload_type", kPtH264}, {"rtx_payload_type", 102}, {"encode", true}, {"decode", true}},
                    {{"name", "VP8"}, {"type", "video"}, {"priority", 2000}, {"payload_type", kPtVp8}, {"rtx_payload_type", 104}, {"encode", false}, {"decode", true}}
                })}
            }}
        };
        if (!sws_.sendText(sel.dump())) {
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(StreamStatus::Error);
            }
            sws_.requestStop();
            return;
        }
        selectedTransportMode_ = chosenMode;
        phase_ = HandshakePhase::ReadySentSelect;
        PSC_LOG_INFO("STREAM", "Sent Stream OP 1 Select Protocol (H264/VP8 + " + chosenMode + " + DAVE)");
    } else if (op == 4) {  // Session Description
        if (phase_ != HandshakePhase::ReadySentSelect || !d.is_object()) {
            PSC_LOG_WARN("STREAM", "Ignoring out-of-phase or malformed Stream OP 4");
            return;
        }
        uint8_t validatedKey[32] {};
        if (!extractValidatedStreamSecretKey(d, validatedKey)) {
            PSC_LOG_ERROR("STREAM", "Invalid or missing 32-byte secret_key in Stream OP 4");
            std::memset(secretKey_, 0, sizeof(secretKey_));
            udpReady_.store(false);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(StreamStatus::Error);
            }
            sws_.requestStop();
            return;
        }
        const std::string negotiatedMode = (d.contains("mode") && d["mode"].is_string())
            ? d["mode"].get<std::string>() : "";
        if (negotiatedMode.empty() || negotiatedMode != selectedTransportMode_) {
            PSC_LOG_ERROR("STREAM", "Stream OP 4 mode mismatch: got='" + negotiatedMode +
                         "' expected='" + selectedTransportMode_ + "'");
            std::memset(secretKey_, 0, sizeof(secretKey_));
            udpReady_.store(false);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(StreamStatus::Error);
            }
            sws_.requestStop();
            return;
        }
        uint16_t daveVer = 0;
        if (!parseStreamStrictUint16(d, "dave_protocol_version", daveVer) ||
            daveVer > DaveSession::maxProtocolVersion()) {
            PSC_LOG_ERROR("STREAM", "Invalid or unsupported dave_protocol_version in Stream OP 4 (fail-closed)");
            std::memset(secretKey_, 0, sizeof(secretKey_));
            udpReady_.store(false);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(StreamStatus::Error);
            }
            sws_.requestStop();
            return;
        }
        useAes256Gcm_ = (negotiatedMode == "aead_aes256_gcm_rtpsize");
        std::memcpy(secretKey_, validatedKey, sizeof(secretKey_));
        Mode modeCopy = Mode::None;
        std::string uid;
        std::string rtcId;
        std::string rtcChanId;
        std::string skeyCopy;
        std::string targetUid;
        std::function<void(const std::string&)> errCbCopy;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            modeCopy = mode_;
            uid = selfUserId_;
            rtcId = rtcServerId_;
            rtcChanId = rtcChannelId_;
            skeyCopy = streamKey_;
            targetUid = streamerUserId_;
        }
        {
            std::lock_guard<std::mutex> lock(cbMutex_);
            errCbCopy = errorCb_;
        }

        const uint64_t groupId = computeStreamDaveGroupId(rtcId, rtcChanId, skeyCopy);
        PSC_LOG_INFO("STREAM", "Stream DAVE init group_id=" + std::to_string(groupId) + " rtc_server_id=" + rtcId);

        kpState_ = KeyPackageState::Unsent;
        if (daveVer > 0) {
            if (!targetUid.empty()) {
                dave_.addRecognizedUser(targetUid);
            }
            if (!dave_.init(daveVer, groupId, uid, selfSsrc_)) {
                PSC_LOG_ERROR("STREAM", "Mandatory Stream DAVE init failed; aborting stream (fail-closed)");
                std::memset(secretKey_, 0, sizeof(secretKey_));
                failClosed();
                return;
            }
            if (modeCopy == Mode::Broadcasting) {
                dave_.assignVideoSsrc(videoSsrc_, 4 /* DAVE_CODEC_H264 */);
            }
            if (dave_.hasExternalSender()) {
                if (!sendDaveKeyPackage()) {
                    PSC_LOG_ERROR("STREAM", "Failed sending initial Stream DAVE OP 26; failing closed");
                    std::memset(secretKey_, 0, sizeof(secretKey_));
                    failClosed();
                    return;
                }
                kpState_ = KeyPackageState::Sent;
            }
        } else {
            dave_.prepareProtocolTransition(0, 0);
        }

        phase_ = HandshakePhase::SessionReady;
        udpReady_.store(true);

        if (modeCopy == Mode::Watching) {
            sendMediaSinkWants();
            const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
            if (vssrc != 0) {
                requestPliFromGateway(vssrc);
            }
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(StreamStatus::Watching);
            }
        } else if (modeCopy == Mode::Broadcasting) {
            int capW = 1280, capH = 720, capFps = 30, capBitrateKbps = 4500;
            std::string extUrl;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                resolveStreamQualityParams(config_.stream.quality, capW, capH, capFps, capBitrateKbps);
                activeCapW_ = capW;
                activeCapH_ = capH;
                activeCapFps_ = capFps;
                activeCapBitrateKbps_ = capBitrateKbps;
                extUrl = config_.stream.externalSourceUrl;
            }
            txVideoPacketCount_.store(0, std::memory_order_relaxed);
            txVideoOctetCount_.store(0, std::memory_order_relaxed);
            captureReadyPending_.store(false, std::memory_order_relaxed);
            captureFailedPending_.store(false, std::memory_order_relaxed);
            captureEofPending_.store(false, std::memory_order_relaxed);
            lastSrSentMs_ = nowStreamMs();
            lastKeyframeRefreshMs_ = lastSrSentMs_;
            const bool capOk = capture_.start(
                capW,
                capH,
                capFps,
                capBitrateKbps,
                [this, gen](const uint8_t* data, size_t len, bool /*isKf*/, uint64_t pts90k) {
                    if (sessionGen_.load(std::memory_order_acquire) == gen) {
                        publishEncodedH264(data, len, pts90k);
                    }
                },
                [this, gen, errCbCopy](const std::string& errMsg) {
                    if (sessionGen_.load(std::memory_order_acquire) != gen) {
                        return;
                    }
                    if (errCbCopy) {
                        errCbCopy(errMsg);
                    }
                    captureFailedPending_.store(true, std::memory_order_release);
                },
                extUrl,
                [this, gen](const std::string& backend, int w, int h, int fps) {
                    if (sessionGen_.load(std::memory_order_acquire) != gen) {
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> lock(stateMutex_);
                        activeCapW_ = w;
                        activeCapH_ = h;
                        activeCapFps_ = fps;
                        streamLabel_ = "PS4 " + std::to_string(h) + "p" + std::to_string(fps) + " (" + backend + ")";
                    }
                    captureReadyPending_.store(true, std::memory_order_release);
                },
                [this, gen](CaptureEndReason reason, const std::string& /*detail*/) {
                    if (sessionGen_.load(std::memory_order_acquire) != gen) {
                        return;
                    }
                    if (reason == CaptureEndReason::Eof) {
                        captureEofPending_.store(true, std::memory_order_release);
                    } else if (reason != CaptureEndReason::Cancelled) {
                        captureFailedPending_.store(true, std::memory_order_release);
                    }
                });
            if (!capOk) {
                PSC_LOG_ERROR("STREAM", "Failed to start Ps4VideoCapture worker");
                if (errCbCopy) {
                    errCbCopy("Go Live capture failed to start");
                }
                captureFailedPending_.store(true, std::memory_order_release);
                notifyStatus(StreamStatus::Error);
                sws_.requestStop();
                return;
            }
            notifyStatus(StreamStatus::Connecting);
        }

        if (!mediaThread_.joinable()) {
            if (!mediaThread_.start([this]() { mediaLoop(); }, 1024u * 1024u)) {
                PSC_LOG_ERROR("STREAM", "Failed to start StreamEngine mediaThread");
                udpReady_.store(false);
                notifyStatus(StreamStatus::Error);
                sws_.requestStop();
                return;
            }
        }
        PSC_LOG_INFO("STREAM", "Stream session ready (daveVer=" + std::to_string(daveVer) +
                     " video_codec=" + d.value("video_codec", "unknown") +
                     " mode=" + negotiatedMode + ")");
    } else if (op == 11) {
        if (d.contains("user_ids") && d["user_ids"].is_array()) {
            for (const auto& u : d["user_ids"]) {
                if (u.is_string()) {
                    dave_.addRecognizedUser(u.get<std::string>());
                }
            }
        }
        if (mode_ == Mode::Broadcasting) {
            capture_.requestKeyframe();
        }
    } else if (op == 12) {  // Client Connect / Remote Video SSRC
        if (!d.is_object()) {
            return;
        }
        std::string uid;
        parseStreamStrictString(d, "user_id", uid);
        if (!uid.empty()) {
            dave_.addRecognizedUser(uid);
        }
        if (mode_ == Mode::Broadcasting) {
            capture_.requestKeyframe();
        }
        std::string targetUid;
        Mode curMode = Mode::None;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            targetUid = streamerUserId_;
            curMode = mode_;
        }
        if (curMode == Mode::Watching && !targetUid.empty() && !uid.empty() && uid != targetUid) {
            return;
        }
        uint32_t vssrc = 0;
        uint32_t rssrc = 0;
        parseStreamStrictUint32(d, "video_ssrc", vssrc);
        parseStreamStrictUint32(d, "rtx_ssrc", rssrc);
        if (vssrc != 0) {
            const uint32_t prevVssrc = remoteVideoSsrc_.exchange(vssrc, std::memory_order_relaxed);
            if (vssrc != prevVssrc || rssrc != 0) {
                // Clear stale RTX SSRC when streamer video_ssrc changes without a new rtx_ssrc (A12).
                remoteRtxSsrc_.store(rssrc, std::memory_order_relaxed);
            }
            PSC_LOG_INFO("STREAM", "Remote video_ssrc=" + std::to_string(vssrc) +
                         " rtx_ssrc=" + std::to_string(rssrc) + " user=" + uid);
            sendMediaSinkWants();
            if (udpReady_.load(std::memory_order_relaxed)) {
                requestPliFromGateway(vssrc);
            }
        }
    } else if (op == 13) {
        std::string uid;
        if (d.is_object() && parseStreamStrictString(d, "user_id", uid) && !uid.empty()) {
            dave_.removeRecognizedUser(uid);
        }
    } else if (op == 21) {  // DAVE Prepare Transition
        if (phase_ != HandshakePhase::SessionReady) {
            PSC_LOG_WARN("STREAM", "Ignoring out-of-phase Stream DAVE OP 21");
            return;
        }
        uint16_t tid = 0;
        uint16_t protoVer = 0;
        if (!d.is_object() ||
            !parseStreamStrictUint16(d, "transition_id", tid) ||
            !parseStreamStrictUint16(d, "protocol_version", protoVer) ||
            protoVer > DaveSession::maxProtocolVersion()) {
            PSC_LOG_WARN("STREAM", "Rejecting malformed Stream DAVE OP 21 (fail-closed)");
            return;
        }
        PSC_LOG_INFO("STREAM", "Stream DAVE OP 21 PrepareTransition tid=" + std::to_string(tid) +
                     " protoVer=" + std::to_string(protoVer));
        if (protoVer > 0 && !dave_.isInitialized()) {
            Mode modeCopy = Mode::None;
            std::string uid, rtcId, rtcChanId, skeyCopy;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                modeCopy = mode_;
                uid = selfUserId_;
                rtcId = rtcServerId_;
                rtcChanId = rtcChannelId_;
                skeyCopy = streamKey_;
            }
            const uint64_t groupId = computeStreamDaveGroupId(rtcId, rtcChanId, skeyCopy);
            if (!dave_.init(protoVer, groupId, uid, selfSsrc_)) {
                failClosed();
                return;
            }
            if (modeCopy == Mode::Broadcasting) {
                dave_.assignVideoSsrc(videoSsrc_, 4 /* DAVE_CODEC_H264 */);
            }
        }
        dave_.prepareProtocolTransition(tid, protoVer);
        if (tid != 0 && !sendReadyForTransition(tid)) {
            PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 23 on OP 21; failing closed");
            failClosed();
            return;
        }
    } else if (op == 22) {  // DAVE Execute Transition
        if (phase_ != HandshakePhase::SessionReady) {
            PSC_LOG_WARN("STREAM", "Ignoring out-of-phase Stream DAVE OP 22");
            return;
        }
        uint16_t tid = 0;
        if (!d.is_object() || !parseStreamStrictUint16(d, "transition_id", tid)) {
            return;
        }
        const DaveTransitionResult tres = dave_.executeTransition(tid);
        if (tres == DaveTransitionResult::InstallFailed) {
            PSC_LOG_ERROR("STREAM", "Stream DAVE OP 22 failed installing TX ratchet tid=" + std::to_string(tid) + "; failing closed");
            failClosed();
            return;
        }
        PSC_LOG_INFO("STREAM", "Stream DAVE OP 22 ExecuteTransition tid=" + std::to_string(tid) +
                     " applied=" + (tres == DaveTransitionResult::Applied ? "1" : "0"));
        if (tres == DaveTransitionResult::Applied && mode_ == Mode::Broadcasting) {
            capture_.requestKeyframe();
        }
    } else if (op == 24) {  // DAVE Prepare Epoch
        if (phase_ != HandshakePhase::SessionReady) {
            PSC_LOG_WARN("STREAM", "Ignoring out-of-phase Stream DAVE OP 24");
            return;
        }
        if (!d.is_object() || !d.contains("epoch") || d["epoch"].is_boolean() || !d["epoch"].is_number_integer()) {
            return;
        }
        const int64_t epochVal = d["epoch"].get<int64_t>();
        uint16_t protoVer = 0;
        if (epochVal < 0 || !parseStreamStrictUint16(d, "protocol_version", protoVer) ||
            protoVer > DaveSession::maxProtocolVersion()) {
            return;
        }
        const uint64_t epoch = static_cast<uint64_t>(epochVal);
        PSC_LOG_INFO("STREAM", "Stream DAVE OP 24 PrepareEpoch epoch=" + std::to_string(epoch) +
                     " protoVer=" + std::to_string(protoVer));
        if (epoch >= 1 && protoVer > 0) {
            bool didChangeSession = false;
            if (!dave_.isInitialized() || dave_.protocolVersion() != protoVer) {
                Mode modeCopy = Mode::None;
                std::string uid, rtcId, rtcChanId, skeyCopy;
                {
                    std::lock_guard<std::mutex> lock(stateMutex_);
                    modeCopy = mode_;
                    uid = selfUserId_;
                    rtcId = rtcServerId_;
                    rtcChanId = rtcChannelId_;
                    skeyCopy = streamKey_;
                }
                const uint64_t groupId = computeStreamDaveGroupId(rtcId, rtcChanId, skeyCopy);
                if (!dave_.init(protoVer, groupId, uid, selfSsrc_)) {
                    failClosed();
                    return;
                }
                if (modeCopy == Mode::Broadcasting) {
                    dave_.assignVideoSsrc(videoSsrc_, 4 /* DAVE_CODEC_H264 */);
                }
                didChangeSession = true;
            } else if (epoch == 1) {
                dave_.reset();
                didChangeSession = true;
            }
            if (didChangeSession) {
                kpState_ = KeyPackageState::Unsent;
                if (!sendDaveKeyPackage()) {
                    PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 26 on OP 24; failing closed");
                    failClosed();
                    return;
                }
                kpState_ = KeyPackageState::Sent;
            }
        }
    }
    } catch (const nlohmann::json::exception& e) {
        PSC_LOG_WARN("STREAM", std::string("Ignoring malformed Stream JSON payload: ") + e.what());
    }
}

void StreamEngine::handleStreamBinary(const std::vector<uint8_t>& bin, uint64_t gen) {
    if (bin.size() < 3) {
        return;
    }
    voiceSeq_ = readBe16(bin.data());
    const uint8_t op = bin[2];
    const uint8_t* payload = bin.data() + 3;
    const size_t payloadLen = bin.size() - 3;

    auto failClosed = [&]() {
        dave_.markFailed();
        udpReady_.store(false);
        if (sessionGen_.load(std::memory_order_acquire) == gen) {
            notifyStatus(StreamStatus::Error);
        }
        sws_.requestStop();
    };

    if (op == 25) {
        PSC_LOG_INFO("STREAM", "Stream DAVE RX OP 25 External Sender (" + std::to_string(payloadLen) + "B)");
        dave_.setExternalSender(payload, payloadLen);
        if (kpState_ == KeyPackageState::Unsent) {
            if (!sendDaveKeyPackage()) {
                PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 26 after OP 25; failing closed");
                failClosed();
                return;
            }
            kpState_ = KeyPackageState::Sent;
        }
    } else if (op == 27) {
        PSC_LOG_INFO("STREAM", "Stream DAVE RX OP 27 Proposals (" + std::to_string(payloadLen) + "B)");
        const auto cw = dave_.processProposals(payload, payloadLen);
        if (!cw.empty()) {
            flushStreamText();
            std::vector<uint8_t> out(1 + cw.size());
            out[0] = 28;
            std::memcpy(out.data() + 1, cw.data(), cw.size());
            if (!sws_.sendBinary(out.data(), out.size())) {
                PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 28; failing closed");
                failClosed();
                return;
            }
        }
    } else if (op == 29 && payloadLen > 2) {
        const uint16_t tid = readBe16(payload);
        const DaveCommitStatus res = dave_.processCommit(tid, payload + 2, payloadLen - 2);
        PSC_LOG_INFO("STREAM", "Stream DAVE RX OP 29 Commit transition=" + std::to_string(tid) +
                     " status=" + std::to_string(static_cast<int>(res)) +
                     " daveReady=" + (dave_.isReadyToEncrypt() ? "1" : "0"));
        if (res == DaveCommitStatus::Applied) {
            mlsInvalidCount_ = 0;
            kpState_ = KeyPackageState::Confirmed;
            if (tid != 0 && !sendReadyForTransition(tid)) {
                PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 23 after OP 29; failing closed");
                failClosed();
                return;
            }
            if (mode_ == Mode::Broadcasting && tid == 0) {
                capture_.requestKeyframe();
            }
            const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
            if (vssrc != 0 && udpReady_.load(std::memory_order_relaxed)) {
                requestPliFromGateway(vssrc);
            }
        } else if (res == DaveCommitStatus::Ignored) {
            // Ignored commits must not emit OP 23 or OP 31.
        } else if (mlsInvalidCount_ < 3) {
            ++mlsInvalidCount_;
            PSC_LOG_WARN("STREAM", "Stream DAVE OP 29 Commit failed; sending OP 31 and resetting MLS (" +
                         std::to_string(mlsInvalidCount_) + "/3)");
            if (!sendInvalidCommitWelcome(tid)) {
                PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 31 after OP 29; failing closed");
                failClosed();
                return;
            }
            dave_.reset();
            kpState_ = KeyPackageState::Unsent;
            if (!sendDaveKeyPackage()) {
                PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 26 after OP 31; failing closed");
                failClosed();
                return;
            }
            kpState_ = KeyPackageState::Sent;
        } else {
            PSC_LOG_ERROR("STREAM", "Stream DAVE OP 29 Commit failed >3 times; failing closed");
            failClosed();
        }
    } else if (op == 30 && payloadLen > 2) {
        const uint16_t tid = readBe16(payload);
        const bool ok = dave_.processWelcome(tid, payload + 2, payloadLen - 2);
        PSC_LOG_INFO("STREAM", "Stream DAVE RX OP 30 Welcome transition=" + std::to_string(tid) +
                     " ok=" + (ok ? "1" : "0") +
                     " daveReady=" + (dave_.isReadyToEncrypt() ? "1" : "0"));
        if (ok) {
            mlsInvalidCount_ = 0;
            kpState_ = KeyPackageState::Confirmed;
            if (tid != 0 && !sendReadyForTransition(tid)) {
                PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 23 after OP 30; failing closed");
                failClosed();
                return;
            }
            if (mode_ == Mode::Broadcasting && tid == 0) {
                capture_.requestKeyframe();
            }
            const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
            if (vssrc != 0 && udpReady_.load(std::memory_order_relaxed)) {
                requestPliFromGateway(vssrc);
            }
        } else if (mlsInvalidCount_ < 3) {
            ++mlsInvalidCount_;
            PSC_LOG_WARN("STREAM", "Stream DAVE OP 30 Welcome failed; sending OP 31 and resetting MLS (" +
                         std::to_string(mlsInvalidCount_) + "/3)");
            if (!sendInvalidCommitWelcome(tid)) {
                PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 31 after OP 30; failing closed");
                failClosed();
                return;
            }
            dave_.reset();
            kpState_ = KeyPackageState::Unsent;
            if (!sendDaveKeyPackage()) {
                PSC_LOG_ERROR("STREAM", "Failed sending Stream DAVE OP 26 after OP 31; failing closed");
                failClosed();
                return;
            }
            kpState_ = KeyPackageState::Sent;
        } else {
            PSC_LOG_ERROR("STREAM", "Stream DAVE OP 30 Welcome failed >3 times; failing closed");
            failClosed();
        }
    }
}

bool StreamEngine::sendDaveKeyPackage() {
    flushStreamText();
    const auto kp = dave_.getMarshalledKeyPackage();
    if (kp.empty()) {
        return false;
    }
    std::vector<uint8_t> out(1 + kp.size());
    out[0] = 26;
    std::memcpy(out.data() + 1, kp.data(), kp.size());
    return sws_.sendBinary(out.data(), out.size());
}

bool StreamEngine::sendReadyForTransition(uint16_t transitionId) {
    if (transitionId == 0) {
        return true;
    }
    flushStreamText();
    nlohmann::json ready = {
        {"op", 23},
        {"d", {{"transition_id", transitionId}}}
    };
    return sws_.sendText(ready.dump());
}

bool StreamEngine::sendInvalidCommitWelcome(uint16_t transitionId) {
    flushStreamText();
    nlohmann::json inv = {
        {"op", 31},
        {"d", {{"transition_id", transitionId}}}
    };
    return sws_.sendText(inv.dump());
}

void StreamEngine::enqueueStreamText(const std::string& jsonText) {
    std::lock_guard<std::mutex> lock(streamTxMutex_);
    streamTxQueue_.push_back(jsonText);
}

void StreamEngine::flushStreamText() {
    std::deque<std::string> batch;
    {
        std::lock_guard<std::mutex> lock(streamTxMutex_);
        batch.swap(streamTxQueue_);
    }
    for (const auto& msg : batch) {
        if (!sws_.sendText(msg)) {
            break;
        }
    }
}

void StreamEngine::sendMediaSinkWants() {
    nlohmann::json dObj = {{"any", 100}};
    const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
    if (vssrc != 0) {
        const std::string vkey = std::to_string(vssrc);
        dObj[vkey] = 100;
        dObj["pixelCounts"] = {{vkey, 1280 * 720}};
    }
    nlohmann::json wants = {
        {"op", 15},
        {"d", std::move(dObj)}
    };
    enqueueStreamText(wants.dump());
}

bool StreamEngine::performUdpDiscovery(const std::string& serverIp,
                                       uint16_t serverPort,
                                       uint32_t ssrc,
                                       std::string& outExternalIp,
                                       uint16_t& outExternalPort) {
    if (udpSock_ >= 0) {
        close(udpSock_);
        udpSock_ = -1;
    }

    struct ScopedFd {
        int fd = -1;
        ~ScopedFd() {
            if (fd >= 0) {
                close(fd);
            }
        }
    } sock{socket(AF_INET, SOCK_DGRAM, 0)};
    if (sock.fd < 0) {
        return false;
    }

    sockaddr_in remote {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(serverPort);
    if (inet_pton(AF_INET, serverIp.c_str(), &remote.sin_addr) != 1) {
        return false;
    }

    if (connect(sock.fd, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) < 0) {
        return false;
    }

    timeval tv { 2, 0 };
    setsockopt(sock.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int bufSz = 524288;
    setsockopt(sock.fd, SOL_SOCKET, SO_RCVBUF, &bufSz, sizeof(bufSz));
    setsockopt(sock.fd, SOL_SOCKET, SO_SNDBUF, &bufSz, sizeof(bufSz));

    uint8_t req[74] {};
    writeBe16(req + 0, 1);
    writeBe16(req + 2, 70);
    writeBe32(req + 4, ssrc);
    if (send(sock.fd, req, sizeof(req), 0) != sizeof(req)) {
        return false;
    }

    uint8_t resp[74] {};
    const ssize_t n = recv(sock.fd, resp, sizeof(resp), 0);
    if (n < 74 || readBe16(resp) != 2) {
        return false;
    }

    resp[71] = '\0';
    outExternalIp = reinterpret_cast<const char*>(resp + 8);
    outExternalPort = readBe16(resp + 72);

    const int fl = fcntl(sock.fd, F_GETFL, 0);
    if (fl < 0 || fcntl(sock.fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        return false;
    }
    udpSock_ = sock.fd;
    sock.fd = -1;
    return true;
}

bool StreamEngine::sendAeadRtpPacket(const uint8_t* rtpHdr,
                                     size_t hdrLen,
                                     const uint8_t* payload,
                                     size_t payloadLen) {
    if (udpSock_ < 0 || !udpReady_.load(std::memory_order_relaxed)) {
        return false;
    }

    const uint32_t counter = aeadNonceCounter_.fetch_add(1, std::memory_order_relaxed);
    std::vector<uint8_t> pkt(hdrLen + payloadLen + 16 + 4);
    std::memcpy(pkt.data(), rtpHdr, hdrLen);

    size_t cipherLen = payloadLen;
    if (useAes256Gcm_) {
        uint8_t nonce12[12] {};
        std::memcpy(nonce12, &counter, sizeof(counter));
        uint8_t tag[16] {};
        if (!encryptAes256GcmRtp(secretKey_, nonce12, rtpHdr, hdrLen, payload, payloadLen, pkt.data() + hdrLen, tag)) {
            return false;
        }
        std::memcpy(pkt.data() + hdrLen + payloadLen, tag, 16);
        cipherLen = payloadLen + 16;
        std::memcpy(pkt.data() + hdrLen + cipherLen, nonce12, 4);
    } else {
        uint8_t nonce[24] {};
        std::memcpy(nonce, &counter, sizeof(counter));
        unsigned long long xCipherLen = 0;
        if (crypto_aead_xchacha20poly1305_ietf_encrypt(
                pkt.data() + hdrLen,
                &xCipherLen,
                payload,
                payloadLen,
                rtpHdr,
                hdrLen,
                nullptr,
                nonce,
                secretKey_) != 0) {
            return false;
        }
        cipherLen = static_cast<size_t>(xCipherLen);
        std::memcpy(pkt.data() + hdrLen + cipherLen, nonce, 4);
    }
    pkt.resize(hdrLen + cipherLen + 4);

    for (int attempt = 0; attempt < 5; ++attempt) {
        ssize_t sent = -1;
        int err = 0;
        {
            std::lock_guard<std::mutex> lock(udpSendMutex_);
            sent = send(udpSock_, pkt.data(), pkt.size(), 0);
            err = errno;
        }
        if (sent > 0) {
            return true;
        }
        if (err != EAGAIN && err != EWOULDBLOCK && err != ENOBUFS) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(300));
    }
    const uint32_t drops = txUdpDropCount_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (drops <= 10) {
        PSC_LOG_WARN("STREAM", "UDP send dropped after retries (drops=" + std::to_string(drops) + ")");
    }
    return false;
}

void StreamEngine::sendRtcpPli(uint32_t mediaSsrc) {
    if (udpSock_ < 0 || !udpReady_.load(std::memory_order_relaxed) || mediaSsrc == 0) {
        return;
    }
    uint8_t rtcpHdr[8] {};
    rtcpHdr[0] = 0x81;  // V=2, P=0, FMT=1 (PLI)
    rtcpHdr[1] = 206;   // PSFB
    writeBe16(rtcpHdr + 2, 2);
    writeBe32(rtcpHdr + 4, selfSsrc_);

    uint8_t mediaSsrcBe[4] {};
    writeBe32(mediaSsrcBe, mediaSsrc);
    sendAeadRtpPacket(rtcpHdr, sizeof(rtcpHdr), mediaSsrcBe, sizeof(mediaSsrcBe));
    lastPliSentMs_ = nowStreamMs();
    if (pliSentCount_ < 5) {
        ++pliSentCount_;
        PSC_LOG_INFO("STREAM", "Sent RTCP PLI ssrc=" + std::to_string(mediaSsrc) +
                     " hasKey=" + (hasForwardedKeyframe_ ? "1" : "0"));
    }
}

void StreamEngine::sendRtcpNack(uint32_t mediaSsrc, uint16_t pid, uint16_t blp) {
    if (udpSock_ < 0 || !udpReady_.load(std::memory_order_relaxed) || mediaSsrc == 0) {
        return;
    }
    uint8_t rtcpHdr[8] {};
    rtcpHdr[0] = 0x81;  // V=2, P=0, FMT=1 (NACK)
    rtcpHdr[1] = 205;   // RTPFB
    writeBe16(rtcpHdr + 2, 3);
    writeBe32(rtcpHdr + 4, selfSsrc_);

    uint8_t body[8] {};
    writeBe32(body + 0, mediaSsrc);
    writeBe16(body + 4, pid);
    writeBe16(body + 6, blp);
    sendAeadRtpPacket(rtcpHdr, sizeof(rtcpHdr), body, sizeof(body));
}

void StreamEngine::receiveAndProcessUdp(int64_t nowMs) {
    if (udpSock_ < 0) {
        return;
    }

    auto pendingTotalBytes = [&]() -> size_t {
        size_t sum = 0;
        for (const auto& pf : pendingFrames_) {
            for (const auto& pkt : pf.packets) {
                sum += pkt.payload.size();
            }
        }
        return sum;
    };

    uint8_t buf[2048];
    while (true) {
        const ssize_t n = recv(udpSock_, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        if (n < 8 + 16 + 4) {
            continue;
        }

        // Authenticate ALL RTCP packets before acting on PLI/FIR/NACK (M6).
        if (buf[1] >= 200 && buf[1] <= 206) {
            handleIncomingRtcp(buf, static_cast<size_t>(n), nowMs);
            continue;
        }

        const bool hasPadding = (buf[0] & 0x20u) != 0;
        const bool hasExt = (buf[0] & 0x10u) != 0;
        const size_t csrcCount = buf[0] & 0x0Fu;
        size_t aadLen = 12 + csrcCount * 4;
        if (hasExt) {
            if (static_cast<size_t>(n) < aadLen + 4 + 16 + 4) {
                continue;
            }
            aadLen += 4;
        }

        const size_t total = static_cast<size_t>(n);
        if (total < aadLen + 16 + 4) {
            continue;
        }

        const size_t cipherLen = total - aadLen - 4;
        std::vector<uint8_t> plain(cipherLen);
        unsigned long long plainLen = 0;
        bool decOk = false;
        if (useAes256Gcm_) {
            if (cipherLen >= 16) {
                uint8_t nonce12[12] {};
                std::memcpy(nonce12, buf + total - 4, 4);
                const size_t ctLen = cipherLen - 16;
                decOk = decryptAes256GcmRtp(
                    secretKey_, nonce12, buf, aadLen, buf + aadLen, ctLen, buf + aadLen + ctLen, plain.data());
                plainLen = static_cast<unsigned long long>(ctLen);
            }
        } else {
            uint8_t nonce[24] {};
            std::memcpy(nonce, buf + total - 4, 4);
            decOk = (crypto_aead_xchacha20poly1305_ietf_decrypt(
                plain.data(),
                &plainLen,
                nullptr,
                buf + aadLen,
                cipherLen,
                buf,
                aadLen,
                nonce,
                secretKey_) == 0);
        }
        if (!decOk) {
            continue;
        }

        size_t mediaOffset = 0;
        if (hasExt) {
            const uint16_t extWords = readBe16(buf + 12 + csrcCount * 4 + 2);
            mediaOffset = static_cast<size_t>(extWords) * 4;
            if (mediaOffset >= plainLen) {
                continue;
            }
        }

        size_t mediaLen = static_cast<size_t>(plainLen) - mediaOffset;
        if (hasPadding && mediaLen > 0) {
            const uint8_t padBytes = plain[static_cast<size_t>(plainLen) - 1];
            if (padBytes > 0 && padBytes <= mediaLen) {
                mediaLen -= padBytes;
            }
        }
        if (mediaLen == 0) {
            continue;
        }

        const uint8_t* media = plain.data() + mediaOffset;
        const uint8_t pt = buf[1] & 0x7Fu;
        const bool marker = (buf[1] & 0x80u) != 0;
        uint16_t rtpSeq = readBe16(buf + 2);
        const uint32_t rtpTs = readBe32(buf + 4);
        uint32_t ssrc = readBe32(buf + 8);

        std::string senderId;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            senderId = streamerUserId_;
        }

        if (pt == kPtOpus) {
            std::vector<uint8_t> opusFrame;
            if (!dave_.decryptOpusFrame(senderId, media, mediaLen, opusFrame)) {
                continue;
            }
            if (!opusDec_) {
                int err = 0;
                opusDec_ = opus_decoder_create(Ps4Audio::kSampleRate, 2, &err);
                if (err != OPUS_OK) {
                    opusDec_ = nullptr;
                }
            }
            if (opusDec_) {
                int16_t pcm[Ps4Audio::kOpusFrameSamples * 2] {};
                if (opus_decode(static_cast<OpusDecoder*>(opusDec_), opusFrame.data(),
                                static_cast<opus_int32>(opusFrame.size()), pcm,
                                Ps4Audio::kOpusFrameSamples, 0) == Ps4Audio::kOpusFrameSamples) {
                    audio_.writeStreamPlaybackFrame48kStereo(pcm);
                }
            }
            continue;
        }

        // Unwrap RFC 4588 RTX packets (PT 102/104) back to primary stream seq/PT/SSRC (A12).
        uint8_t effectivePt = pt;
        if (pt == kPtH264Rtx || pt == kPtVp8Rtx) {
            if (mediaLen <= 2) {
                continue;
            }
            const uint32_t primarySsrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
            if (primarySsrc == 0) {
                continue;
            }
            const uint32_t expectedRtx = remoteRtxSsrc_.load(std::memory_order_relaxed);
            if (expectedRtx != 0 && ssrc != expectedRtx) {
                continue;
            }
            rtpSeq = readBe16(media);
            media += 2;
            mediaLen -= 2;
            effectivePt = (pt == kPtH264Rtx) ? kPtH264 : kPtVp8;
            ssrc = primarySsrc;
        }

        if (effectivePt != kPtH264 && effectivePt != kPtVp8) {
            continue;
        }

        uint32_t curRemoteVssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
        if (curRemoteVssrc == 0 && ssrc != 0) {
            remoteVideoSsrc_.store(ssrc, std::memory_order_relaxed);
            curRemoteVssrc = ssrc;
            sendMediaSinkWants();
        }
        if (curRemoteVssrc != 0 && ssrc != curRemoteVssrc) {
            continue;
        }
        if (rxWindowSsrc_ != curRemoteVssrc) {
            resetRxWindow(curRemoteVssrc);
        }

        markRxSeqSeen(rtpSeq);

        if (hasLastCompletedSeq_) {
            const int16_t seqFromDone = static_cast<int16_t>(rtpSeq - lastCompletedSeq_);
            if (seqFromDone <= 0) {
                continue;
            }
            const int16_t windowSpan = static_cast<int16_t>(rxHighestSeq_ - lastCompletedSeq_);
            if (windowSpan > 1 && windowSpan <= 128 && (nowMs - lastNackSentMs_) >= 40) {
                uint16_t pid = 0;
                uint16_t blp = 0;
                bool hasMissing = false;
                for (int16_t offset = 1; offset < windowSpan; ++offset) {
                    const uint16_t cand = static_cast<uint16_t>(lastCompletedSeq_ + static_cast<uint16_t>(offset));
                    if (!isRxSeqSeen(cand)) {
                        if (!hasMissing) {
                            pid = cand;
                            hasMissing = true;
                        } else {
                            const int16_t rel = static_cast<int16_t>(cand - pid);
                            if (rel >= 1 && rel <= 16) {
                                blp = static_cast<uint16_t>(blp | (1u << (rel - 1)));
                            }
                        }
                    }
                }
                if (hasMissing) {
                    sendRtcpNack(curRemoteVssrc, pid, blp);
                    lastNackSentMs_ = nowMs;
                }
            }
        }

        if (isVideoTsDropped(rtpTs)) {
            continue;
        }
        if (mediaLen > kMaxPendingFrameBytes || mediaLen > kMaxPendingVideoBytes) {
            markVideoTsDropped(rtpTs);
            needKeyframeAfterLoss_ = true;
            ++rxVideoDropCount_;
            if (curRemoteVssrc != 0 && (nowMs - lastPliSentMs_) > 250) {
                sendRtcpPli(curRemoteVssrc);
            }
            continue;
        }

        auto findBucketIdx = [&]() -> int {
            for (size_t i = 0; i < pendingFrames_.size(); ++i) {
                if (pendingFrames_[i].rtpTs == rtpTs &&
                    pendingFrames_[i].ssrc == ssrc &&
                    pendingFrames_[i].codecPt == effectivePt) {
                    return static_cast<int>(i);
                }
            }
            return -1;
        };

        int bucketIdx = findBucketIdx();
        bool dropCurrent = false;
        if (bucketIdx < 0) {
            while (pendingFrames_.size() >= kMaxPendingVideoFrames ||
                   (pendingTotalBytes() + mediaLen) > kMaxPendingVideoBytes) {
                if (pendingFrames_.empty()) {
                    dropCurrent = true;
                    break;
                }
                markVideoTsDropped(pendingFrames_.front().rtpTs);
                needKeyframeAfterLoss_ = true;
                ++rxVideoDropCount_;
                pendingFrames_.erase(pendingFrames_.begin());
            }
            if (dropCurrent) {
                markVideoTsDropped(rtpTs);
                needKeyframeAfterLoss_ = true;
                ++rxVideoDropCount_;
                continue;
            }
            pendingFrames_.push_back(PendingVideoFrame{rtpTs, ssrc, effectivePt, nowMs, false, 0, 0, {}});
            bucketIdx = static_cast<int>(pendingFrames_.size()) - 1;
        }

        bool duplicate = false;
        for (const auto& existing : pendingFrames_[static_cast<size_t>(bucketIdx)].packets) {
            if (existing.seq == rtpSeq) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            const auto& curBucket = pendingFrames_[static_cast<size_t>(bucketIdx)];
            if (curBucket.packets.size() >= kMaxPendingPacketsPerFrame ||
                (curBucket.totalBytes + mediaLen) > kMaxPendingFrameBytes) {
                const uint32_t dropTs = curBucket.rtpTs;
                markVideoTsDropped(dropTs);
                needKeyframeAfterLoss_ = true;
                pendingFrames_.erase(
                    std::remove_if(pendingFrames_.begin(), pendingFrames_.end(),
                                   [dropTs](const PendingVideoFrame& item) { return item.rtpTs == dropTs; }),
                    pendingFrames_.end());
                ++rxVideoDropCount_;
                if (curRemoteVssrc != 0 && (nowMs - lastPliSentMs_) > 250) {
                    sendRtcpPli(curRemoteVssrc);
                }
                continue;
            }
            while ((pendingTotalBytes() + mediaLen) > kMaxPendingVideoBytes && pendingFrames_.size() > 1) {
                const auto& front = pendingFrames_.front();
                if (front.rtpTs == rtpTs && front.ssrc == ssrc && front.codecPt == effectivePt) {
                    break;
                }
                markVideoTsDropped(front.rtpTs);
                needKeyframeAfterLoss_ = true;
                pendingFrames_.erase(pendingFrames_.begin());
                ++rxVideoDropCount_;
            }
            bucketIdx = findBucketIdx();
            if (bucketIdx < 0 || (pendingTotalBytes() + mediaLen) > kMaxPendingVideoBytes) {
                if (bucketIdx >= 0) {
                    const uint32_t dropTs = pendingFrames_[static_cast<size_t>(bucketIdx)].rtpTs;
                    markVideoTsDropped(dropTs);
                    needKeyframeAfterLoss_ = true;
                    pendingFrames_.erase(
                        std::remove_if(pendingFrames_.begin(), pendingFrames_.end(),
                                       [dropTs](const PendingVideoFrame& item) { return item.rtpTs == dropTs; }),
                        pendingFrames_.end());
                    ++rxVideoDropCount_;
                }
                if (curRemoteVssrc != 0 && (nowMs - lastPliSentMs_) > 250) {
                    sendRtcpPli(curRemoteVssrc);
                }
                continue;
            }
            RtpVideoPacket pkt;
            pkt.seq = rtpSeq;
            pkt.payload.assign(media, media + mediaLen);
            auto& target = pendingFrames_[static_cast<size_t>(bucketIdx)];
            target.totalBytes += mediaLen;
            target.packets.push_back(std::move(pkt));
            std::sort(target.packets.begin(), target.packets.end(),
                      [](const RtpVideoPacket& a, const RtpVideoPacket& b) {
                          return static_cast<int16_t>(a.seq - b.seq) < 0;
                      });
        }
        auto& finalBucket = pendingFrames_[static_cast<size_t>(bucketIdx)];
        if (marker) {
            finalBucket.hasMarker = true;
            finalBucket.markerSeq = rtpSeq;
        }

        const bool readyNow = isVideoFrameCompleteAndValid(finalBucket) &&
            (hasLastCompletedSeq_
                ? (finalBucket.packets.front().seq == static_cast<uint16_t>(lastCompletedSeq_ + 1u))
                : ((nowMs - finalBucket.firstPktMs) >= 18));

        if (readyNow) {
            PendingVideoFrame readyFrame = std::move(finalBucket);
            const uint32_t doneTs = readyFrame.rtpTs;
            lastCompletedSeq_ = readyFrame.packets.back().seq;
            hasLastCompletedSeq_ = true;
            pendingFrames_.erase(
                std::remove_if(pendingFrames_.begin(), pendingFrames_.end(),
                               [doneTs](const PendingVideoFrame& item) {
                                   return item.rtpTs == doneTs ||
                                          static_cast<int32_t>(item.rtpTs - doneTs) < 0;
                               }),
                pendingFrames_.end());
            assembleAndForwardPending(readyFrame, nowMs);
        }
    }

    purgeExpiredPendingFrames(nowMs);
}

void StreamEngine::purgeExpiredPendingFrames(int64_t nowMs) {
    bool purgedAny = false;
    for (auto it = pendingFrames_.begin(); it != pendingFrames_.end();) {
        const bool firstFrameMature = !hasLastCompletedSeq_ && (nowMs - it->firstPktMs) >= 18;
        if (firstFrameMature && isVideoFrameCompleteAndValid(*it)) {
            PendingVideoFrame readyFrame = std::move(*it);
            const uint32_t doneTs = readyFrame.rtpTs;
            lastCompletedSeq_ = readyFrame.packets.back().seq;
            hasLastCompletedSeq_ = true;
            pendingFrames_.erase(
                std::remove_if(pendingFrames_.begin(), pendingFrames_.end(),
                               [doneTs](const PendingVideoFrame& item) {
                                   return item.rtpTs == doneTs ||
                                          static_cast<int32_t>(item.rtpTs - doneTs) < 0;
                               }),
                pendingFrames_.end());
            assembleAndForwardPending(readyFrame, nowMs);
            break;
        }
        if ((nowMs - it->firstPktMs) > 65) {
            const bool frontContiguous = !hasLastCompletedSeq_ ||
                (!it->packets.empty() && it->packets.front().seq == static_cast<uint16_t>(lastCompletedSeq_ + 1u));
            if (isVideoFrameCompleteAndValid(*it) && frontContiguous) {
                PendingVideoFrame readyFrame = std::move(*it);
                lastCompletedSeq_ = readyFrame.packets.back().seq;
                hasLastCompletedSeq_ = true;
                it = pendingFrames_.erase(it);
                assembleAndForwardPending(readyFrame, nowMs);
                continue;
            }
            if (!it->packets.empty()) {
                if (!hasLastCompletedSeq_ ||
                    static_cast<int16_t>(it->packets.back().seq - lastCompletedSeq_) > 0) {
                    lastCompletedSeq_ = it->packets.back().seq;
                    hasLastCompletedSeq_ = true;
                }
            }
            markVideoTsDropped(it->rtpTs);
            needKeyframeAfterLoss_ = true;
            if (rxVideoDropCount_ < 5) {
                const uint16_t s0 = it->packets.empty() ? 0 : it->packets.front().seq;
                const uint16_t s1 = it->packets.empty() ? 0 : it->packets.back().seq;
                PSC_LOG_WARN("STREAM", "Timeout video frame ts=" + std::to_string(it->rtpTs) +
                             " pkts=" + std::to_string(it->packets.size()) +
                             " seq=" + std::to_string(s0) + ".." + std::to_string(s1) +
                             " marker=" + (it->hasMarker ? "1" : "0"));
            }
            ++rxVideoDropCount_;
            purgedAny = true;
            it = pendingFrames_.erase(it);
        } else {
            ++it;
        }
    }
    const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
    if (purgedAny && vssrc != 0 && (nowMs - lastPliSentMs_) > 250) {
        if (!hasForwardedKeyframe_ || needKeyframeAfterLoss_) {
            sendRtcpPli(vssrc);
        }
    }
}

bool StreamEngine::isVideoFrameCompleteAndValid(const PendingVideoFrame& pf) const {
    if (!pf.hasMarker || pf.packets.empty() || pf.packets.back().seq != pf.markerSeq) {
        return false;
    }
    for (size_t pi = 1; pi < pf.packets.size(); ++pi) {
        if (static_cast<uint16_t>(pf.packets[pi].seq - pf.packets[pi - 1].seq) != 1) {
            return false;
        }
    }
    if (pf.codecPt == kPtH264) {
        bool inFuA = false;
        uint8_t activeFuType = 0;
        for (const auto& pkt : pf.packets) {
            if (pkt.payload.empty()) {
                return false;
            }
            const uint8_t nt = pkt.payload[0] & 0x1Fu;
            if (nt == 24) {  // STAP-A: malformed packet invalidates entire frame (A12).
                if (inFuA || pkt.payload.size() < 4) {
                    return false;
                }
                size_t off = 1;
                size_t subCount = 0;
                while (off < pkt.payload.size()) {
                    if (off + 2 > pkt.payload.size()) {
                        return false;
                    }
                    const uint16_t sz = readBe16(pkt.payload.data() + off);
                    off += 2;
                    if (sz == 0 || off + sz > pkt.payload.size()) {
                        return false;
                    }
                    off += sz;
                    ++subCount;
                }
                if (subCount == 0 || off != pkt.payload.size()) {
                    return false;
                }
            } else if (nt == 28) {
                if (pkt.payload.size() < 2) {
                    return false;
                }
                const bool sBit = (pkt.payload[1] & 0x80u) != 0;
                const bool eBit = (pkt.payload[1] & 0x40u) != 0;
                const uint8_t innerType = pkt.payload[1] & 0x1Fu;
                // RFC 6184 forbids single-packet FU-A with both S=1 and E=1 (A12).
                if (sBit && eBit) {
                    return false;
                }
                if (sBit) {
                    if (inFuA) {
                        return false;
                    }
                    inFuA = true;
                    activeFuType = innerType;
                } else if (!inFuA || innerType != activeFuType) {
                    return false;
                }
                if (eBit) {
                    inFuA = false;
                    activeFuType = 0;
                }
            } else {
                if (inFuA) {
                    return false;
                }
            }
        }
        if (inFuA) {
            return false;
        }
    }
    return true;
}

void StreamEngine::assembleAndForwardPending(const PendingVideoFrame& pf, int64_t nowMs) {
    frameAssembly_.clear();
    for (const auto& pkt : pf.packets) {
        if (pf.codecPt == kPtH264) {
            handleH264Rtp(pkt.payload.data(), pkt.payload.size(), pf.rtpTs, false);
        } else {
            handleVp8Rtp(pkt.payload.data(), pkt.payload.size(), pf.rtpTs, false);
        }
    }
    if (!frameAssembly_.empty() && decryptAndForwardVideoFrame(pf.codecPt)) {
        lastDecodedFrameMs_ = nowMs;
    }
    frameAssembly_.clear();
}

void StreamEngine::handleH264Rtp(const uint8_t* media, size_t mediaLen, uint32_t /*rtpTs*/, bool /*marker*/) {
    if (mediaLen < 1) {
        return;
    }
    static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
    const uint8_t nalType = media[0] & 0x1Fu;

    if (nalType >= 1 && nalType <= 23) {
        frameAssembly_.insert(frameAssembly_.end(), kSc, kSc + 4);
        frameAssembly_.insert(frameAssembly_.end(), media, media + mediaLen);
    } else if (nalType == 24) {  // STAP-A: validate all lengths before appending (A12).
        size_t off = 1;
        bool valid = true;
        while (off < mediaLen) {
            if (off + 2 > mediaLen) {
                valid = false;
                break;
            }
            const uint16_t sz = readBe16(media + off);
            off += 2;
            if (sz == 0 || off + sz > mediaLen) {
                valid = false;
                break;
            }
            off += sz;
        }
        if (!valid) {
            return;
        }
        off = 1;
        while (off + 2 <= mediaLen) {
            const uint16_t sz = readBe16(media + off);
            off += 2;
            frameAssembly_.insert(frameAssembly_.end(), kSc, kSc + 4);
            frameAssembly_.insert(frameAssembly_.end(), media + off, media + off + sz);
            off += sz;
        }
    } else if (nalType == 28 && mediaLen >= 2) {  // FU-A
        const bool startBit = (media[1] & 0x80u) != 0;
        if (startBit) {
            const uint8_t origHdr = static_cast<uint8_t>((media[0] & 0xE0u) | (media[1] & 0x1Fu));
            frameAssembly_.insert(frameAssembly_.end(), kSc, kSc + 4);
            frameAssembly_.push_back(origHdr);
        }
        frameAssembly_.insert(frameAssembly_.end(), media + 2, media + mediaLen);
    }
}

void StreamEngine::handleVp8Rtp(const uint8_t* media, size_t mediaLen, uint32_t /*rtpTs*/, bool /*marker*/) {
    if (mediaLen < 2) {
        return;
    }
    size_t off = 1;
    const uint8_t b0 = media[0];
    if (b0 & 0x80u) {  // X bit
        if (off >= mediaLen) return;
        const uint8_t ext = media[off++];
        if (ext & 0x80u) {  // I (PictureID)
            if (off >= mediaLen) return;
            if (media[off] & 0x80u) {
                off += 2;
            } else {
                off += 1;
            }
        }
        if (ext & 0x40u) {  // L (TL0PICIDX)
            off += 1;
        }
        if (ext & 0x30u) {  // T/K (TID/KEYIDX)
            off += 1;
        }
    }
    if (off < mediaLen) {
        frameAssembly_.insert(frameAssembly_.end(), media + off, media + mediaLen);
    }
}

bool StreamEngine::decryptAndForwardVideoFrame(int codecType) {
    std::string senderId;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        senderId = streamerUserId_;
    }

    std::vector<uint8_t> plainVideo;
    if (!dave_.decryptVideoFrame(senderId, frameAssembly_.data(), frameAssembly_.size(), plainVideo)) {
        if (rxVideoDaveFailCount_ < 5) {
            PSC_LOG_WARN("STREAM", "DAVE video decrypt failed sender=" + senderId +
                         " len=" + std::to_string(frameAssembly_.size()));
        }
        ++rxVideoDaveFailCount_;
        return false;
    }

    bool isKeyframe = false;
    if (codecType == kPtH264) {
        for (size_t i = 0; i + 3 < plainVideo.size(); ++i) {
            if (plainVideo[i] == 0 && plainVideo[i + 1] == 0) {
                if (plainVideo[i + 2] == 1) {
                    const uint8_t nt = plainVideo[i + 3] & 0x1Fu;
                    if (nt == 5) {
                        isKeyframe = true;
                        break;
                    }
                } else if (i + 4 < plainVideo.size() && plainVideo[i + 2] == 0 && plainVideo[i + 3] == 1) {
                    const uint8_t nt = plainVideo[i + 4] & 0x1Fu;
                    if (nt == 5) {
                        isKeyframe = true;
                        break;
                    }
                }
            }
        }
    } else if (codecType == kPtVp8 && !plainVideo.empty()) {
        isKeyframe = ((plainVideo[0] & 0x01u) == 0);
    }

    if (isKeyframe) {
        hasForwardedKeyframe_ = true;
        needKeyframeAfterLoss_ = false;
    } else if (needKeyframeAfterLoss_) {
        const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
        const int64_t nowMs = nowStreamMs();
        if (vssrc != 0 && (nowMs - lastPliSentMs_) > 250) {
            sendRtcpPli(vssrc);
        }
        return false;
    }

    if (rxVideoDiagCount_ < 5) {
        ++rxVideoDiagCount_;
        char hexBuf[32] {};
        const size_t nHex = std::min<size_t>(8, plainVideo.size());
        for (size_t i = 0; i < nHex; ++i) {
            std::snprintf(hexBuf + i * 3, sizeof(hexBuf) - i * 3, "%02X ", plainVideo[i]);
        }
        PSC_LOG_INFO("STREAM", "RX decrypted frame pt=" + std::to_string(codecType) +
                     " bytes=" + std::to_string(plainVideo.size()) +
                     " key=" + (isKeyframe ? "1" : "0") +
                     " head=[" + std::string(hexBuf) + "]");
    }

    videoServer_.publishCompressedFrame(static_cast<uint32_t>(codecType), plainVideo.data(), plainVideo.size());
    ++decodedVideoFrames_;
    if (decodedVideoFrames_ == 1 || (decodedVideoFrames_ % 180) == 0) {
        PSC_LOG_INFO("STREAM", "Forwarded RX video frames=" + std::to_string(decodedVideoFrames_) +
                     " bytes=" + std::to_string(plainVideo.size()));
    }
    return true;
}

void StreamEngine::handleIncomingRtcp(const uint8_t* pkt, size_t total, int64_t nowMs) {
    constexpr size_t kAadLen = 8;
    if (total < kAadLen + 16 + 4) {
        return;
    }
    const size_t cipherLen = total - kAadLen - 4;
    std::vector<uint8_t> plain(cipherLen);
    unsigned long long plainLen = 0;
    bool decOk = false;
    if (useAes256Gcm_) {
        if (cipherLen >= 16) {
            uint8_t nonce12[12] {};
            std::memcpy(nonce12, pkt + total - 4, 4);
            const size_t ctLen = cipherLen - 16;
            decOk = decryptAes256GcmRtp(
                secretKey_, nonce12, pkt, kAadLen, pkt + kAadLen, ctLen, pkt + kAadLen + ctLen, plain.data());
            plainLen = static_cast<unsigned long long>(ctLen);
        }
    } else {
        uint8_t nonce[24] {};
        std::memcpy(nonce, pkt + total - 4, 4);
        decOk = (crypto_aead_xchacha20poly1305_ietf_decrypt(
            plain.data(),
            &plainLen,
            nullptr,
            pkt + kAadLen,
            cipherLen,
            pkt,
            kAadLen,
            nonce,
            secretKey_) == 0);
    }
    if (!decOk) {
        return;
    }

    // Reconstruct authenticated RTCP buffer (8-byte clear header + decrypted body).
    std::vector<uint8_t> rtcp(kAadLen + static_cast<size_t>(plainLen));
    std::memcpy(rtcp.data(), pkt, kAadLen);
    if (plainLen > 0) {
        std::memcpy(rtcp.data() + kAadLen, plain.data(), static_cast<size_t>(plainLen));
    }

    size_t pos = 0;
    while (pos + 4 <= rtcp.size()) {
        const uint8_t b0 = rtcp[pos];
        if ((b0 & 0xC0u) != 0x80u) {
            break;
        }
        const bool hasPad = (b0 & 0x20u) != 0;
        const uint8_t fmt = b0 & 0x1Fu;
        const uint8_t pt = rtcp[pos + 1];
        const size_t subLen = (static_cast<size_t>(readBe16(rtcp.data() + pos + 2)) + 1u) * 4u;
        if (subLen < 8 || pos + subLen > rtcp.size()) {
            break;
        }
        size_t payloadEnd = pos + subLen;
        if (hasPad) {
            const uint8_t padBytes = rtcp[payloadEnd - 1];
            if (padBytes == 0 || padBytes > (subLen - 4)) {
                break;
            }
            payloadEnd -= padBytes;
        }
        if (payloadEnd >= pos + 12) {
            const uint32_t mediaSsrc = readBe32(rtcp.data() + pos + 8);
            if (pt == 206 && fmt == 1 && mode_ == Mode::Broadcasting) {
                if ((videoSsrc_ == 0 || mediaSsrc == videoSsrc_) && (nowMs - lastRxPliHandledMs_) >= 250) {
                    lastRxPliHandledMs_ = nowMs;
                    capture_.requestKeyframe();
                }
            } else if (pt == 206 && fmt == 4 && mode_ == Mode::Broadcasting) {
                const uint32_t senderSsrc = readBe32(rtcp.data() + pos + 4);
                size_t fciOff = pos + 12;
                while (fciOff + 8 <= payloadEnd) {
                    const uint32_t targetSsrc = readBe32(rtcp.data() + fciOff);
                    const uint8_t firSeq = rtcp[fciOff + 4];
                    fciOff += 8;
                    if (videoSsrc_ == 0 || targetSsrc == videoSsrc_) {
                        const uint64_t pairKey = (static_cast<uint64_t>(senderSsrc) << 32) | targetSsrc;
                        auto it = lastFirSeqByPair_.find(pairKey);
                        if (it == lastFirSeqByPair_.end() || it->second != firSeq) {
                            if (it == lastFirSeqByPair_.end() && lastFirSeqByPair_.size() >= 32) {
                                lastFirSeqByPair_.clear();
                            }
                            lastFirSeqByPair_[pairKey] = firSeq;
                            if ((nowMs - lastRxPliHandledMs_) >= 250) {
                                lastRxPliHandledMs_ = nowMs;
                                capture_.requestKeyframe();
                            }
                        }
                    }
                }
            } else if (pt == 205 && fmt == 1 && mode_ == Mode::Broadcasting) {
                if (videoSsrc_ == 0 || mediaSsrc == videoSsrc_) {
                    handleRtcpNackFci(rtcp.data() + pos + 12, payloadEnd - (pos + 12));
                }
            }
        }
        pos += subLen;
    }
}

void StreamEngine::handleRtcpNackFci(const uint8_t* fci, size_t fciLen) {
    size_t off = 0;
    int retransmitted = 0;
    while (off + 4 <= fciLen && retransmitted < 64) {
        const uint16_t pid = readBe16(fci + off);
        const uint16_t blp = readBe16(fci + off + 2);
        off += 4;
        retransmitRtxPacket(pid);
        ++retransmitted;
        for (uint16_t b = 0; b < 16 && retransmitted < 64; ++b) {
            if ((blp & (1u << b)) != 0) {
                retransmitRtxPacket(static_cast<uint16_t>(pid + 1u + b));
                ++retransmitted;
            }
        }
    }
}

void StreamEngine::retransmitRtxPacket(uint16_t origSeq) {
    uint32_t ts = 0;
    bool marker = false;
    std::vector<uint8_t> rtxPayload;
    {
        std::lock_guard<std::mutex> rlk(rtxMutex_);
        const SentRtpPacket& slot = rtxRing_[origSeq & (kRtxRingSize - 1)];
        if (!slot.valid || slot.seq != origSeq || slot.payload.empty()) {
            return;
        }
        ts = slot.ts;
        marker = slot.marker;
        rtxPayload.resize(2 + slot.payload.size());
        writeBe16(rtxPayload.data(), origSeq);
        std::memcpy(rtxPayload.data() + 2, slot.payload.data(), slot.payload.size());
    }

    uint8_t rtpHdr[12] {};
    rtpHdr[0] = 0x80;
    rtpHdr[1] = static_cast<uint8_t>(kPtH264Rtx | (marker ? 0x80u : 0x00u));
    writeBe16(rtpHdr + 2, rtxRtpSeq_++);
    writeBe32(rtpHdr + 4, ts);
    writeBe32(rtpHdr + 8, rtxSsrc_);
    sendAeadRtpPacket(rtpHdr, sizeof(rtpHdr), rtxPayload.data(), rtxPayload.size());
}

void StreamEngine::sendRtcpSenderReport() {
    if (udpSock_ < 0 || !udpReady_.load(std::memory_order_relaxed) || videoSsrc_ == 0) {
        return;
    }
    const uint64_t nowMonoUs = nowStreamUs();
    const auto nowSys = std::chrono::system_clock::now();
    const auto usecSinceEpoch = std::chrono::duration_cast<std::chrono::microseconds>(
        nowSys.time_since_epoch()).count();
    const uint64_t unixSec = static_cast<uint64_t>(usecSinceEpoch / 1000000LL);
    const uint64_t unixUsec = static_cast<uint64_t>(usecSinceEpoch % 1000000LL);
    const uint32_t ntpSec = static_cast<uint32_t>(unixSec + 2208988800ULL);
    const uint32_t ntpFrac = static_cast<uint32_t>((unixUsec << 32) / 1000000ULL);

    TxSrAnchor snap;
    {
        std::lock_guard<std::mutex> slk(txSrMutex_);
        snap = txSrAnchor_;
    }
    const uint64_t deltaUs = (snap.valid && nowMonoUs > snap.monoUs) ? (nowMonoUs - snap.monoUs) : 0ULL;
    const uint32_t projectedRtpTs = snap.rtpTs + static_cast<uint32_t>((deltaUs * 90ULL) / 1000ULL);

    uint8_t rtcpHdr[8] {};
    rtcpHdr[0] = 0x80;  // V=2, P=0, RC=0
    rtcpHdr[1] = 200;   // Sender Report (SR)
    writeBe16(rtcpHdr + 2, 6);
    writeBe32(rtcpHdr + 4, videoSsrc_);

    uint8_t body[20] {};
    writeBe32(body + 0, ntpSec);
    writeBe32(body + 4, ntpFrac);
    writeBe32(body + 8, projectedRtpTs);
    writeBe32(body + 12, txVideoPacketCount_.load(std::memory_order_relaxed));
    writeBe32(body + 16, txVideoOctetCount_.load(std::memory_order_relaxed));
    sendAeadRtpPacket(rtcpHdr, sizeof(rtcpHdr), body, sizeof(body));
}

void StreamEngine::publishEncodedH264(const uint8_t* annexBData, size_t len, uint64_t pts90k) {
    if (!running_.load(std::memory_order_relaxed) || !udpReady_.load(std::memory_order_relaxed) ||
        !annexBData || len < 4) {
        return;
    }

    if (!dave_.isReadyToEncrypt()) {
        const int64_t nowMs = nowStreamMs();
        if (daveWaitStartMs_ == 0) {
            daveWaitStartMs_ = nowMs;
        } else if (!loggedDaveWait_ && (nowMs - daveWaitStartMs_) > 1500) {
            loggedDaveWait_ = true;
            PSC_LOG_WARN("STREAM", "Waiting for Stream DAVE encryptor key ratchet (active=1, ready=0)");
        }
        needKeyframeOnDaveReady_.store(true, std::memory_order_relaxed);
        return;
    }
    daveWaitStartMs_ = 0;
    loggedDaveWait_ = false;
    if (needKeyframeOnDaveReady_.exchange(false, std::memory_order_relaxed)) {
        capture_.requestKeyframe();
    }

    std::vector<uint8_t> daveOut;
    if (!dave_.encryptVideoFrame(videoSsrc_, annexBData, len, daveOut) || daveOut.empty()) {
        if (txVideoDaveFailCount_ < 5) {
            ++txVideoDaveFailCount_;
            PSC_LOG_WARN("STREAM", "TX Go Live DAVE encrypt skipped/failed (active=" +
                         std::string(dave_.isActive() ? "1" : "0") + " len=" + std::to_string(len) + ")");
        }
        return;
    }

    struct NalSpan {
        size_t offset;
        size_t length;
    };
    std::vector<NalSpan> nalus;

    size_t i = 0;
    size_t currentStart = 0;
    bool inNal = false;
    while (i + 2 < daveOut.size()) {
        bool isSc = false;
        size_t scLen = 0;
        if (i + 3 < daveOut.size() && daveOut[i] == 0 && daveOut[i + 1] == 0 &&
            daveOut[i + 2] == 0 && daveOut[i + 3] == 1) {
            isSc = true;
            scLen = 4;
        } else if (daveOut[i] == 0 && daveOut[i + 1] == 0 && daveOut[i + 2] == 1) {
            isSc = true;
            scLen = 3;
        }

        if (isSc) {
            if (inNal && i > currentStart) {
                nalus.push_back(NalSpan{currentStart, i - currentStart});
            }
            i += scLen;
            currentStart = i;
            inNal = true;
        } else {
            ++i;
        }
    }
    if (inNal && daveOut.size() > currentStart) {
        nalus.push_back(NalSpan{currentStart, daveOut.size() - currentStart});
    } else if (nalus.empty()) {
        nalus.push_back(NalSpan{0, daveOut.size()});
    }

    const uint32_t ts32 = static_cast<uint32_t>(pts90k & 0xFFFFFFFFu);
    bool publishedSrAnchor = false;
    uint32_t pktsInBurst = 0;

    auto sendAndCacheVideoRtp = [&](uint16_t seq, bool marker, const uint8_t* payload, size_t payloadLen) {
        uint8_t rtpHdr[12] {};
        rtpHdr[0] = 0x80;
        rtpHdr[1] = static_cast<uint8_t>(kPtH264 | (marker ? 0x80u : 0x00u));
        writeBe16(rtpHdr + 2, seq);
        writeBe32(rtpHdr + 4, ts32);
        writeBe32(rtpHdr + 8, videoSsrc_);
        {
            std::lock_guard<std::mutex> rlk(rtxMutex_);
            SentRtpPacket& slot = rtxRing_[seq & (kRtxRingSize - 1)];
            slot.valid = true;
            slot.seq = seq;
            slot.ts = ts32;
            slot.marker = marker;
            slot.payload.assign(payload, payload + payloadLen);
        }
        if (sendAeadRtpPacket(rtpHdr, sizeof(rtpHdr), payload, payloadLen)) {
            if (!publishedSrAnchor) {
                publishedSrAnchor = true;
                std::lock_guard<std::mutex> slk(txSrMutex_);
                txSrAnchor_ = TxSrAnchor{true, ts32, nowStreamUs()};
            }
            txVideoPacketCount_.fetch_add(1, std::memory_order_relaxed);
            txVideoOctetCount_.fetch_add(static_cast<uint32_t>(payloadLen), std::memory_order_relaxed);
        }
        ++pktsInBurst;
        if ((pktsInBurst % 6u) == 0u) {
            std::this_thread::sleep_for(std::chrono::microseconds(150));
        }
    };

    for (size_t ni = 0; ni < nalus.size(); ++ni) {
        const uint8_t* nal = daveOut.data() + nalus[ni].offset;
        const size_t nalLen = nalus[ni].length;
        const bool isLastNal = (ni + 1 == nalus.size());
        if (nalLen == 0) {
            continue;
        }

        if (nalLen <= kMaxRtpPayload) {
            sendAndCacheVideoRtp(videoRtpSeq_++, isLastNal, nal, nalLen);
        } else {
            // RFC 6184 FU-A fragmentation
            const uint8_t nalHdr = nal[0];
            const uint8_t fuIndicator = static_cast<uint8_t>((nalHdr & 0xE0u) | 28u);
            const uint8_t nalType = nalHdr & 0x1Fu;
            size_t pos = 1;
            const size_t maxChunk = kMaxRtpPayload - 2;
            uint8_t fuPkt[kMaxRtpPayload] {};

            while (pos < nalLen) {
                const bool isStart = (pos == 1);
                const size_t chunk = std::min(maxChunk, nalLen - pos);
                const bool isEnd = (pos + chunk >= nalLen);

                fuPkt[0] = fuIndicator;
                fuPkt[1] = static_cast<uint8_t>((isStart ? 0x80u : 0u) | (isEnd ? 0x40u : 0u) | nalType);
                std::memcpy(fuPkt + 2, nal + pos, chunk);

                sendAndCacheVideoRtp(videoRtpSeq_++, isLastNal && isEnd, fuPkt, 2 + chunk);
                pos += chunk;
            }
        }
    }

    ++sentVideoFrames_;
    if (sentVideoFrames_ == 1 || (sentVideoFrames_ % 180) == 0) {
        PSC_LOG_INFO("STREAM", "Sent Go Live H264 frames=" + std::to_string(sentVideoFrames_) +
                     " pkts=" + std::to_string(txVideoPacketCount_.load(std::memory_order_relaxed)));
    }
}

void StreamEngine::mediaLoop() {
    while (running_.load(std::memory_order_relaxed)) {
        const int64_t nowMs = nowStreamMs();
        receiveAndProcessUdp(nowMs);

        Mode modeCopy = Mode::None;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            modeCopy = mode_;
        }
        if (pliRequested_.exchange(false, std::memory_order_acq_rel)) {
            const uint32_t target = pliTargetSsrc_.load(std::memory_order_acquire);
            if (target != 0 && udpReady_.load(std::memory_order_relaxed)) {
                sendRtcpPli(target);
            }
        }
        const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
        if (modeCopy == Mode::Watching && vssrc != 0 && dave_.isActive()) {
            const bool needInitialKey = !hasForwardedKeyframe_ && (nowMs - lastPliSentMs_) > 1500;
            const bool stalled = hasForwardedKeyframe_ && (nowMs - lastDecodedFrameMs_) > 3500 &&
                                 (nowMs - lastPliSentMs_) > 2500;
            if (needInitialKey || stalled) {
                sendRtcpPli(vssrc);
            }
        } else if (modeCopy == Mode::Broadcasting && udpReady_.load(std::memory_order_relaxed) &&
                   txVideoPacketCount_.load(std::memory_order_relaxed) > 0) {
            if (lastSrSentMs_ == 0 || (nowMs - lastSrSentMs_) >= 5000) {
                sendRtcpSenderReport();
                lastSrSentMs_ = nowMs;
            }
            if (lastKeyframeRefreshMs_ == 0 || (nowMs - lastKeyframeRefreshMs_) >= 4000) {
                capture_.requestKeyframe();
                lastKeyframeRefreshMs_ = nowMs;
            }
        }

        if (udpSock_ >= 0) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(udpSock_, &rfds);
            timeval tv { 0, 5000 };
            select(udpSock_ + 1, &rfds, nullptr, nullptr, &tv);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

}  // namespace pscordia
