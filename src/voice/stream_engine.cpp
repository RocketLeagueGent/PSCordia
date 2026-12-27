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

std::string selectSupportedTransportMode(const nlohmann::json& readyData, bool& outUseAes256Gcm) {
    bool hasModesField = readyData.contains("modes") && readyData["modes"].is_array();
    bool hasXChaCha = false;
    bool hasAesGcm = false;
    if (hasModesField) {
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
    }
    if (hasAesGcm) {
        outUseAes256Gcm = true;
        return "aead_aes256_gcm_rtpsize";
    }
    if (hasXChaCha || !hasModesField) {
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
        if (!el.is_number_integer()) {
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
        int w = 1280, h = 720, fps = 60, kbps = 4500;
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
    if (running_.load() || mode_ == Mode::None || gwThread_.joinable()) {
        return;
    }
    if (rtcServerId_.empty() || endpoint_.empty() || streamToken_.empty() ||
        voiceSessionId_.empty() || selfUserId_.empty()) {
        return;
    }
    running_.store(true);
    if (!gwThread_.start([this]() { gatewayLoop(); })) {
        running_.store(false);
        status_.store(StreamStatus::Error);
    }
}

void StreamEngine::shutdownSilent() {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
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
    txUdpDropCount_ = 0;
    txVideoPacketCount_.store(0, std::memory_order_relaxed);
    txVideoOctetCount_.store(0, std::memory_order_relaxed);
    lastTxRtpTs_.store(0, std::memory_order_relaxed);
    lastTxMonoUs_.store(0, std::memory_order_relaxed);
    remoteVideoSsrc_.store(0, std::memory_order_relaxed);
    remoteRtxSsrc_.store(0, std::memory_order_relaxed);
    hasLastCompletedSeq_ = false;
    lastCompletedSeq_ = 0;
    lastNackSentMs_ = 0;
    lastRxPliHandledMs_ = 0;
    keyPackagePending_ = false;
    needKeyframeOnDaveReady_.store(false, std::memory_order_relaxed);
    captureReadyPending_.store(false, std::memory_order_relaxed);
    captureFailedPending_.store(false, std::memory_order_relaxed);
    loggedDaveWait_ = false;
    daveWaitStartMs_ = 0;
    lastSrSentMs_ = 0;
    lastKeyframeRefreshMs_ = 0;
    pendingDaveTransitionVer_ = -1;
    mlsInvalidCount_ = 0;
    useAes256Gcm_ = false;
    dave_.shutdown();
}

void StreamEngine::gatewayLoop() {
    std::string ep;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        ep = endpoint_;
    }

    const std::string wssUrl = "wss://" + ep + "/?v=8";
    std::string err;
    const std::string caPath = resolveCaBundlePath();
    if (!sws_.connect(wssUrl, caPath, config_.verifyTls, "PSCordia/0.1", err)) {
        PSC_LOG_ERROR("STREAM", "Stream WS connect failed: " + err);
        notifyStatus(StreamStatus::Error);
        running_.store(false);
        return;
    }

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
        sws_.sendText(ident.dump());
        PSC_LOG_INFO("STREAM", "Sent Stream OP 0 Identify rtc_server_id=" + rtcServerId_);
    }

    remoteVideoSsrc_.store(0, std::memory_order_relaxed);
    remoteRtxSsrc_.store(0, std::memory_order_relaxed);
    hasLastCompletedSeq_ = false;
    lastCompletedSeq_ = 0;
    lastNackSentMs_ = 0;
    lastRxPliHandledMs_ = 0;
    keyPackagePending_ = false;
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
        if (captureReadyPending_.exchange(false, std::memory_order_acq_rel)) {
            int capW = 1280, capH = 720, capFps = 60, capBitrateKbps = 4500;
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
            sws_.sendText(vidOp.dump());
            capture_.requestKeyframe();
            PSC_LOG_INFO("STREAM", "Sent Stream OP 12 video active=true " +
                         std::to_string(capW) + "x" + std::to_string(capH) + "@" + std::to_string(capFps) +
                         " bitrate=" + std::to_string(capBitrateKbps) + "kbps");
            notifyStatus(StreamStatus::Broadcasting);
        }
        if (captureFailedPending_.exchange(false, std::memory_order_acq_rel)) {
            endedWithCaptureError = true;
            notifyStatus(StreamStatus::Error);
            sws_.requestStop();
            break;
        }

        WsFrame frame;
        const int rc = sws_.pollFrame(frame, 20);
        if (rc > 0) {
            if (frame.opcode == WsOpcode::Text) {
                const std::string txt(frame.payload.begin(), frame.payload.end());
                handleStreamText(txt);
            } else if (frame.opcode == WsOpcode::Binary) {
                handleStreamBinary(frame.payload);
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
        status_.load(std::memory_order_relaxed) != StreamStatus::Idle &&
        status_.load(std::memory_order_relaxed) != StreamStatus::Error) {
        notifyStatus(StreamStatus::Idle);
    }
}

void StreamEngine::handleStreamText(const std::string& rawJson) {
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(rawJson);
    } catch (...) {
        return;
    }

    if (j.contains("seq") && j["seq"].is_number_integer()) {
        voiceSeq_ = j["seq"].get<int64_t>();
    }

    const int op = j.value("op", -1);
    const auto& d = j.contains("d") ? j["d"] : nlohmann::json::object();

    if (op == 8) {
        heartbeatIntervalMs_ = d.value("heartbeat_interval", 13750);
    } else if (op == 2) {  // Ready
        selfSsrc_ = d.value("ssrc", static_cast<uint32_t>(0));
        videoSsrc_ = selfSsrc_ + 1;
        rtxSsrc_ = selfSsrc_ + 2;
        videoRtpSeq_ = static_cast<uint16_t>(randombytes_uniform(60000) + 1);
        rtxRtpSeq_ = static_cast<uint16_t>(randombytes_uniform(60000) + 1);
        serverIp_ = d.value("ip", "");
        serverPort_ = static_cast<uint16_t>(d.value("port", 0));

        std::string extIp;
        uint16_t extPort = 0;
        if (!performUdpDiscovery(serverIp_, serverPort_, selfSsrc_, extIp, extPort)) {
            PSC_LOG_ERROR("STREAM", "Stream UDP discovery failed");
            return;
        }

        const std::string chosenMode = selectSupportedTransportMode(d, useAes256Gcm_);
        if (chosenMode.empty()) {
            PSC_LOG_ERROR("STREAM", "No supported AEAD transport mode in Stream OP 2 Ready");
            notifyStatus(StreamStatus::Error);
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
        sws_.sendText(sel.dump());
        PSC_LOG_INFO("STREAM", "Sent Stream OP 1 Select Protocol (H264/VP8 + " + chosenMode + " + DAVE)");
    } else if (op == 4) {  // Session Description
        uint8_t validatedKey[32] {};
        if (!extractValidatedStreamSecretKey(d, validatedKey)) {
            PSC_LOG_ERROR("STREAM", "Invalid or missing 32-byte secret_key in Stream OP 4");
            std::memset(secretKey_, 0, sizeof(secretKey_));
            udpReady_.store(false);
            notifyStatus(StreamStatus::Error);
            sws_.requestStop();
            return;
        }
        const std::string negotiatedMode = (d.contains("mode") && d["mode"].is_string())
            ? d["mode"].get<std::string>() : "";
        if (negotiatedMode == "aead_aes256_gcm_rtpsize") {
            useAes256Gcm_ = true;
        } else if (negotiatedMode == "aead_xchacha20_poly1305_rtpsize") {
            useAes256Gcm_ = false;
        } else {
            PSC_LOG_ERROR("STREAM", "Unsupported transport mode in Stream OP 4: '" + negotiatedMode + "'");
            std::memset(secretKey_, 0, sizeof(secretKey_));
            udpReady_.store(false);
            notifyStatus(StreamStatus::Error);
            sws_.requestStop();
            return;
        }
        std::memcpy(secretKey_, validatedKey, sizeof(secretKey_));

        const uint16_t daveVer = (d.contains("dave_protocol_version") && d["dave_protocol_version"].is_number_integer())
            ? static_cast<uint16_t>(std::max<int64_t>(0, d["dave_protocol_version"].get<int64_t>()))
            : 0;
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

        keyPackagePending_ = false;
        if (daveVer > 0) {
            if (!targetUid.empty()) {
                dave_.addRecognizedUser(targetUid);
            }
            if (!dave_.init(daveVer, groupId, uid, selfSsrc_)) {
                // Fail-closed: never enable UDP if mandatory stream DAVE init failed (C3).
                PSC_LOG_ERROR("STREAM", "Mandatory Stream DAVE init failed; aborting stream (fail-closed)");
                std::memset(secretKey_, 0, sizeof(secretKey_));
                udpReady_.store(false);
                notifyStatus(StreamStatus::Error);
                sws_.requestStop();
                return;
            }
            if (modeCopy == Mode::Broadcasting) {
                dave_.assignVideoSsrc(videoSsrc_, 4 /* DAVE_CODEC_H264 */);
            }
            if (dave_.hasExternalSender()) {
                sendDaveKeyPackage();
                keyPackagePending_ = true;
            }
        } else {
            dave_.prepareProtocolTransition(0, 0);
        }

        udpReady_.store(true);

        if (modeCopy == Mode::Watching) {
            sendMediaSinkWants();
            const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
            if (vssrc != 0) {
                sendRtcpPli(vssrc);
            }
            notifyStatus(StreamStatus::Watching);
        } else if (modeCopy == Mode::Broadcasting) {
            int capW = 1280, capH = 720, capFps = 60, capBitrateKbps = 4500;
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
            lastSrSentMs_ = nowStreamMs();
            lastKeyframeRefreshMs_ = lastSrSentMs_;
            const bool capOk = capture_.start(
                capW,
                capH,
                capFps,
                capBitrateKbps,
                [this](const uint8_t* data, size_t len, bool /*isKf*/, uint64_t pts90k) {
                    publishEncodedH264(data, len, pts90k);
                },
                [this, errCbCopy](const std::string& errMsg) {
                    if (errCbCopy) {
                        errCbCopy(errMsg);
                    }
                    captureFailedPending_.store(true, std::memory_order_release);
                },
                extUrl,
                [this](const std::string& backend, int w, int h, int fps) {
                    {
                        std::lock_guard<std::mutex> lock(stateMutex_);
                        activeCapW_ = w;
                        activeCapH_ = h;
                        activeCapFps_ = fps;
                        streamLabel_ = "PS4 " + std::to_string(h) + "p" + std::to_string(fps) + " (" + backend + ")";
                    }
                    captureReadyPending_.store(true, std::memory_order_release);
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
        const std::string uid = d.value("user_id", "");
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
        const uint32_t vssrc = d.value("video_ssrc", static_cast<uint32_t>(0));
        const uint32_t rssrc = d.value("rtx_ssrc", static_cast<uint32_t>(0));
        if (vssrc != 0) {
            remoteVideoSsrc_.store(vssrc, std::memory_order_relaxed);
            if (rssrc != 0) {
                remoteRtxSsrc_.store(rssrc, std::memory_order_relaxed);
            }
            PSC_LOG_INFO("STREAM", "Remote video_ssrc=" + std::to_string(vssrc) +
                         " rtx_ssrc=" + std::to_string(rssrc) + " user=" + uid);
            sendMediaSinkWants();
            if (udpReady_.load(std::memory_order_relaxed)) {
                sendRtcpPli(vssrc);
            }
        }
    } else if (op == 13) {
        const std::string uid = d.value("user_id", "");
        if (!uid.empty()) {
            dave_.removeRecognizedUser(uid);
        }
    } else if (op == 21) {  // DAVE Prepare Transition
        const uint16_t tid = static_cast<uint16_t>(d.value("transition_id", 0));
        const int protoVer = d.value("protocol_version", -1);
        PSC_LOG_INFO("STREAM", "Stream DAVE OP 21 PrepareTransition tid=" + std::to_string(tid) +
                     " protoVer=" + std::to_string(protoVer));
        if (protoVer >= 0) {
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
                if (!dave_.init(static_cast<uint16_t>(protoVer), groupId, uid, selfSsrc_)) {
                    dave_.markFailed();
                    udpReady_.store(false);
                    notifyStatus(StreamStatus::Error);
                    sws_.requestStop();
                    return;
                }
                if (modeCopy == Mode::Broadcasting) {
                    dave_.assignVideoSsrc(videoSsrc_, 4 /* DAVE_CODEC_H264 */);
                }
            }
            dave_.prepareProtocolTransition(tid, static_cast<uint16_t>(protoVer));
            if (tid != 0) {
                sendReadyForTransition(tid);
            }
        }
    } else if (op == 22) {  // DAVE Execute Transition
        const uint16_t tid = static_cast<uint16_t>(d.value("transition_id", 0));
        const bool applied = dave_.executeTransition(tid);
        PSC_LOG_INFO("STREAM", "Stream DAVE OP 22 ExecuteTransition tid=" + std::to_string(tid) +
                     " applied=" + (applied ? "1" : "0"));
        if (mode_ == Mode::Broadcasting) {
            capture_.requestKeyframe();
        }
    } else if (op == 24) {  // DAVE Prepare Epoch
        const uint64_t epoch = (d.contains("epoch") && d["epoch"].is_number_unsigned())
            ? d["epoch"].get<uint64_t>()
            : ((d.contains("epoch") && d["epoch"].is_number_integer()) ? static_cast<uint64_t>(std::max<int64_t>(0, d["epoch"].get<int64_t>())) : 0ULL);
        const uint16_t protoVer = (d.contains("protocol_version") && d["protocol_version"].is_number_integer())
            ? static_cast<uint16_t>(std::max<int64_t>(0, d["protocol_version"].get<int64_t>()))
            : 1;
        PSC_LOG_INFO("STREAM", "Stream DAVE OP 24 PrepareEpoch epoch=" + std::to_string(epoch) +
                     " protoVer=" + std::to_string(protoVer));
        if (epoch == 1 && protoVer > 0) {
            keyPackagePending_ = false;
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
                    dave_.markFailed();
                    udpReady_.store(false);
                    notifyStatus(StreamStatus::Error);
                    sws_.requestStop();
                    return;
                }
                if (modeCopy == Mode::Broadcasting) {
                    dave_.assignVideoSsrc(videoSsrc_, 4 /* DAVE_CODEC_H264 */);
                }
            } else {
                dave_.reset();
            }
            sendDaveKeyPackage();
            keyPackagePending_ = true;
        }
    }
}

void StreamEngine::handleStreamBinary(const std::vector<uint8_t>& bin) {
    if (bin.size() < 3) {
        return;
    }
    voiceSeq_ = readBe16(bin.data());
    const uint8_t op = bin[2];
    const uint8_t* payload = bin.data() + 3;
    const size_t payloadLen = bin.size() - 3;

    if (op == 25) {
        PSC_LOG_INFO("STREAM", "Stream DAVE RX OP 25 External Sender (" + std::to_string(payloadLen) + "B)");
        dave_.setExternalSender(payload, payloadLen);
        if (!keyPackagePending_) {
            sendDaveKeyPackage();
            keyPackagePending_ = true;
        }
    } else if (op == 27) {
        PSC_LOG_INFO("STREAM", "Stream DAVE RX OP 27 Proposals (" + std::to_string(payloadLen) + "B)");
        const auto cw = dave_.processProposals(payload, payloadLen);
        if (!cw.empty()) {
            std::vector<uint8_t> out(1 + cw.size());
            out[0] = 28;
            std::memcpy(out.data() + 1, cw.data(), cw.size());
            sws_.sendBinary(out.data(), out.size());
        }
    } else if (op == 29 && payloadLen > 2) {
        const uint16_t tid = readBe16(payload);
        const DaveCommitStatus res = dave_.processCommit(tid, payload + 2, payloadLen - 2);
        PSC_LOG_INFO("STREAM", "Stream DAVE RX OP 29 Commit transition=" + std::to_string(tid) +
                     " status=" + std::to_string(static_cast<int>(res)) +
                     " daveReady=" + (dave_.isReadyToEncrypt() ? "1" : "0"));
        if (res == DaveCommitStatus::Applied) {
            mlsInvalidCount_ = 0;
            keyPackagePending_ = false;
            sendReadyForTransition(tid);
            if (mode_ == Mode::Broadcasting && tid == 0) {
                capture_.requestKeyframe();
            }
            const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
            if (vssrc != 0 && udpReady_.load(std::memory_order_relaxed)) {
                sendRtcpPli(vssrc);
            }
        } else if (res == DaveCommitStatus::Ignored) {
            // Ignored commits must not emit OP 23 or OP 31.
        } else if (mlsInvalidCount_ < 3) {
            ++mlsInvalidCount_;
            PSC_LOG_WARN("STREAM", "Stream DAVE OP 29 Commit failed; sending OP 31 and resetting MLS (" +
                         std::to_string(mlsInvalidCount_) + "/3)");
            sendInvalidCommitWelcome(tid);
            dave_.reset();
            keyPackagePending_ = false;
            sendDaveKeyPackage();
            keyPackagePending_ = true;
        } else {
            PSC_LOG_ERROR("STREAM", "Stream DAVE OP 29 Commit failed >3 times; failing closed");
            dave_.markFailed();
            udpReady_.store(false);
            notifyStatus(StreamStatus::Error);
            sws_.requestStop();
        }
    } else if (op == 30 && payloadLen > 2) {
        const uint16_t tid = readBe16(payload);
        const bool ok = dave_.processWelcome(tid, payload + 2, payloadLen - 2);
        PSC_LOG_INFO("STREAM", "Stream DAVE RX OP 30 Welcome transition=" + std::to_string(tid) +
                     " ok=" + (ok ? "1" : "0") +
                     " daveReady=" + (dave_.isReadyToEncrypt() ? "1" : "0"));
        if (ok) {
            mlsInvalidCount_ = 0;
            keyPackagePending_ = false;
            sendReadyForTransition(tid);
            if (mode_ == Mode::Broadcasting && tid == 0) {
                capture_.requestKeyframe();
            }
            const uint32_t vssrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
            if (vssrc != 0 && udpReady_.load(std::memory_order_relaxed)) {
                sendRtcpPli(vssrc);
            }
        } else if (mlsInvalidCount_ < 3) {
            ++mlsInvalidCount_;
            PSC_LOG_WARN("STREAM", "Stream DAVE OP 30 Welcome failed; sending OP 31 and resetting MLS (" +
                         std::to_string(mlsInvalidCount_) + "/3)");
            sendInvalidCommitWelcome(tid);
            dave_.reset();
            keyPackagePending_ = false;
            sendDaveKeyPackage();
            keyPackagePending_ = true;
        } else {
            PSC_LOG_ERROR("STREAM", "Stream DAVE OP 30 Welcome failed >3 times; failing closed");
            dave_.markFailed();
            udpReady_.store(false);
            notifyStatus(StreamStatus::Error);
            sws_.requestStop();
        }
    }
}

void StreamEngine::sendDaveKeyPackage() {
    const auto kp = dave_.getMarshalledKeyPackage();
    if (kp.empty()) {
        return;
    }
    std::vector<uint8_t> out(1 + kp.size());
    out[0] = 26;
    std::memcpy(out.data() + 1, kp.data(), kp.size());
    sws_.sendBinary(out.data(), out.size());
}

void StreamEngine::sendReadyForTransition(uint16_t transitionId) {
    if (transitionId == 0) {
        return;
    }
    nlohmann::json ready = {
        {"op", 23},
        {"d", {{"transition_id", transitionId}}}
    };
    enqueueStreamText(ready.dump());
}

void StreamEngine::sendInvalidCommitWelcome(uint16_t transitionId) {
    nlohmann::json inv = {
        {"op", 31},
        {"d", {{"transition_id", transitionId}}}
    };
    enqueueStreamText(inv.dump());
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
    if (txUdpDropCount_ < 10) {
        ++txUdpDropCount_;
        PSC_LOG_WARN("STREAM", "UDP send dropped after retries (drops=" + std::to_string(txUdpDropCount_) + ")");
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
            const uint32_t expectedRtx = remoteRtxSsrc_.load(std::memory_order_relaxed);
            if (expectedRtx != 0 && ssrc != expectedRtx) {
                continue;
            }
            rtpSeq = readBe16(media);
            media += 2;
            mediaLen -= 2;
            effectivePt = (pt == kPtH264Rtx) ? kPtH264 : kPtVp8;
            const uint32_t primarySsrc = remoteVideoSsrc_.load(std::memory_order_relaxed);
            if (primarySsrc != 0) {
                ssrc = primarySsrc;
            }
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

        if (hasLastCompletedSeq_) {
            const int16_t seqFromDone = static_cast<int16_t>(rtpSeq - lastCompletedSeq_);
            if (seqFromDone <= 0) {
                continue;
            }
            if (seqFromDone > 1 && seqFromDone <= 16 && (nowMs - lastNackSentMs_) >= 40) {
                const uint16_t pid = static_cast<uint16_t>(lastCompletedSeq_ + 1u);
                uint16_t blp = 0;
                const int missing = seqFromDone - 1;
                for (int mi = 1; mi < missing && mi <= 16; ++mi) {
                    blp = static_cast<uint16_t>(blp | (1u << (mi - 1)));
                }
                sendRtcpNack(curRemoteVssrc, pid, blp);
                lastNackSentMs_ = nowMs;
            }
        }

        PendingVideoFrame* bucket = nullptr;
        for (auto& pf : pendingFrames_) {
            if (pf.rtpTs == rtpTs && pf.ssrc == ssrc && pf.codecPt == effectivePt) {
                bucket = &pf;
                break;
            }
        }
        if (!bucket) {
            while (pendingFrames_.size() >= kMaxPendingVideoFrames ||
                   (pendingTotalBytes() + mediaLen) > kMaxPendingVideoBytes) {
                if (pendingFrames_.empty()) {
                    break;
                }
                const auto& dropped = pendingFrames_.front();
                if (rxVideoDropCount_ < 5) {
                    const uint16_t s0 = dropped.packets.empty() ? 0 : dropped.packets.front().seq;
                    const uint16_t s1 = dropped.packets.empty() ? 0 : dropped.packets.back().seq;
                    PSC_LOG_WARN("STREAM", "Drop incomplete video frame ts=" + std::to_string(dropped.rtpTs) +
                                 " pkts=" + std::to_string(dropped.packets.size()) +
                                 " seq=" + std::to_string(s0) + ".." + std::to_string(s1));
                }
                ++rxVideoDropCount_;
                pendingFrames_.erase(pendingFrames_.begin());
            }
            pendingFrames_.push_back(PendingVideoFrame{rtpTs, ssrc, effectivePt, nowMs, false, 0, {}});
            bucket = &pendingFrames_.back();
        }

        bool duplicate = false;
        for (const auto& existing : bucket->packets) {
            if (existing.seq == rtpSeq) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            RtpVideoPacket pkt;
            pkt.seq = rtpSeq;
            pkt.payload.assign(media, media + mediaLen);
            bucket->packets.push_back(std::move(pkt));
            std::sort(bucket->packets.begin(), bucket->packets.end(),
                      [](const RtpVideoPacket& a, const RtpVideoPacket& b) {
                          return static_cast<int16_t>(a.seq - b.seq) < 0;
                      });
        }
        if (marker) {
            bucket->hasMarker = true;
            bucket->markerSeq = rtpSeq;
        }

        auto isBucketReady = [&](const PendingVideoFrame& pf) -> bool {
            if (!pf.hasMarker || pf.packets.empty() || pf.packets.back().seq != pf.markerSeq) {
                return false;
            }
            for (size_t pi = 1; pi < pf.packets.size(); ++pi) {
                if (static_cast<uint16_t>(pf.packets[pi].seq - pf.packets[pi - 1].seq) != 1) {
                    return false;
                }
            }
            if (pf.codecPt == kPtH264) {
                const auto& firstP = pf.packets.front().payload;
                if (firstP.size() >= 2 && (firstP[0] & 0x1Fu) == 28 && (firstP[1] & 0x80u) == 0) {
                    return false;
                }
                const auto& lastP = pf.packets.back().payload;
                if (lastP.size() >= 2 && (lastP[0] & 0x1Fu) == 28 && (lastP[1] & 0x40u) == 0) {
                    return false;
                }
            }
            if (hasLastCompletedSeq_) {
                return pf.packets.front().seq == static_cast<uint16_t>(lastCompletedSeq_ + 1u);
            }
            return (nowMs - pf.firstPktMs) >= 18;
        };

        if (isBucketReady(*bucket)) {
            PendingVideoFrame readyFrame = std::move(*bucket);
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

    bool purgedAny = false;
    for (auto it = pendingFrames_.begin(); it != pendingFrames_.end();) {
        if ((nowMs - it->firstPktMs) > 65) {
            bool contiguous = it->hasMarker && !it->packets.empty() && it->packets.back().seq == it->markerSeq;
            if (contiguous) {
                for (size_t pi = 1; pi < it->packets.size(); ++pi) {
                    if (static_cast<uint16_t>(it->packets[pi].seq - it->packets[pi - 1].seq) != 1) {
                        contiguous = false;
                        break;
                    }
                }
            }
            if (contiguous) {
                PendingVideoFrame readyFrame = std::move(*it);
                lastCompletedSeq_ = readyFrame.packets.back().seq;
                hasLastCompletedSeq_ = true;
                it = pendingFrames_.erase(it);
                assembleAndForwardPending(readyFrame, nowMs);
                continue;
            }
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
    if (purgedAny && !hasForwardedKeyframe_ && vssrc != 0 && (nowMs - lastPliSentMs_) > 1200) {
        sendRtcpPli(vssrc);
    }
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
        if (hasPad && payloadEnd > pos + 8) {
            const uint8_t padBytes = rtcp[payloadEnd - 1];
            if (padBytes > 0 && padBytes <= (payloadEnd - (pos + 8))) {
                payloadEnd -= padBytes;
            }
        }
        if (payloadEnd >= pos + 12) {
            const uint32_t mediaSsrc = readBe32(rtcp.data() + pos + 8);
            if (pt == 206 && (fmt == 1 || fmt == 4) && mode_ == Mode::Broadcasting) {
                if ((videoSsrc_ == 0 || mediaSsrc == videoSsrc_) && (nowMs - lastRxPliHandledMs_) >= 250) {
                    lastRxPliHandledMs_ = nowMs;
                    capture_.requestKeyframe();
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

    const uint32_t baseTs = lastTxRtpTs_.load(std::memory_order_relaxed);
    const uint64_t baseMonoUs = lastTxMonoUs_.load(std::memory_order_relaxed);
    const uint64_t deltaUs = (baseMonoUs > 0 && nowMonoUs > baseMonoUs) ? (nowMonoUs - baseMonoUs) : 0ULL;
    const uint32_t projectedRtpTs = baseTs + static_cast<uint32_t>((deltaUs * 90ULL) / 1000ULL);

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
    lastTxRtpTs_.store(ts32, std::memory_order_relaxed);
    lastTxMonoUs_.store(nowStreamUs(), std::memory_order_relaxed);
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
