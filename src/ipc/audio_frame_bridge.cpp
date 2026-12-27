#include "pscordia/ipc/audio_frame_bridge.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/platform/ps4_audio.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace pscordia {

namespace {

constexpr size_t kMaxQueuedAudioGrains = 4;
constexpr uint32_t kMaxGrainFrames = 1024;
constexpr uint64_t kSendBudgetUs = 60000ULL;
constexpr uint64_t kHandshakeTimeoutUs = 250000ULL;
constexpr uint64_t kClientAckIntervalUs = 25000ULL;

uint64_t defaultBridgeUs() {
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

bool setNonBlocking(int fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) {
        return false;
    }
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

bool sendWithBudgetUs(int fd, const uint8_t* data, size_t len, uint64_t deadlineUs, uint64_t (*clockFn)()) {
    size_t sent = 0;
    while (sent < len) {
        const uint64_t now = clockFn();
        if (now >= deadlineUs) {
            return false;
        }
        const uint64_t remUs = deadlineUs - now;
        const int waitMs = static_cast<int>(std::min<uint64_t>((remUs + 999ULL) / 1000ULL, 30ULL));
        pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        const int prc = poll(&pfd, 1, waitMs);
        if (prc <= 0) {
            if (prc < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            return false;
        }
        const ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        return false;
    }
    return true;
}

bool sendAckPacket(int fd, uint32_t magic, uint32_t counter) {
    const uint32_t ack[2] { magic, counter };
    const uint8_t* p = reinterpret_cast<const uint8_t*>(ack);
    size_t sent = 0;
    const uint64_t deadlineUs = defaultBridgeUs() + 40000ULL;
    while (sent < sizeof(ack)) {
        const ssize_t n = send(fd, p + sent, sizeof(ack) - sent, 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (defaultBridgeUs() >= deadlineUs) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

bool hasNonZeroSample(const int16_t* pcm, size_t sampleCount) {
    for (size_t i = 0; i < sampleCount; ++i) {
        if (pcm[i] != 0) {
            return true;
        }
    }
    return false;
}

}  // namespace

AudioFrameServer::~AudioFrameServer() {
    stop();
}

uint64_t AudioFrameServer::nowUs() const {
    const ClockUsFn fn = clockFn_.load(std::memory_order_relaxed);
    return fn ? fn() : defaultBridgeUs();
}

bool AudioFrameServer::hasClient() const {
    if (!running_.load(std::memory_order_relaxed) ||
        !clientConnected_.load(std::memory_order_relaxed) ||
        !clientHandshakeOk_.load(std::memory_order_relaxed)) {
        return false;
    }
    const uint64_t lastAck = lastClientAckUs_.load(std::memory_order_relaxed);
    const uint64_t cur = nowUs();
    return cur >= lastAck && (cur - lastAck) < kAudioAckLeaseTimeoutUs;
}

bool AudioFrameServer::start(uint16_t port) {
    if (running_.exchange(true)) {
        return true;
    }
    port_.store(port, std::memory_order_relaxed);
    clientConnected_.store(false, std::memory_order_relaxed);
    clientHandshakeOk_.store(false, std::memory_order_relaxed);
    lastClientAckUs_.store(0, std::memory_order_relaxed);

    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) {
        running_.store(false);
        return false;
    }

    int opt = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (!setNonBlocking(listenFd_)) {
        close(listenFd_);
        listenFd_ = -1;
        running_.store(false);
        return false;
    }

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(listenFd_, 2) < 0) {
        close(listenFd_);
        listenFd_ = -1;
        running_.store(false);
        return false;
    }

    socklen_t addrLen = sizeof(addr);
    if (getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0) {
        port_.store(ntohs(addr.sin_port), std::memory_order_relaxed);
    }

    if (!worker_.start([this]() { runLoop(); }, 256u * 1024u)) {
        close(listenFd_);
        listenFd_ = -1;
        running_.store(false);
        return false;
    }
    PSC_LOG_INFO("AUD-IPC", "AudioFrameServer listening on 127.0.0.1:" +
                 std::to_string(port_.load(std::memory_order_relaxed)));
    return true;
}

void AudioFrameServer::stop() {
    if (!running_.exchange(false, std::memory_order_release)) {
        return;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (listenFd_ >= 0) {
        close(listenFd_);
        listenFd_ = -1;
    }
    clientConnected_.store(false, std::memory_order_relaxed);
    clientHandshakeOk_.store(false, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(queueMutex_);
    queue_.clear();
}

bool AudioFrameServer::publishStereoGrain(const int16_t* stereoSamples, uint32_t frameCount) {
    if (!hasClient() || !stereoSamples || frameCount == 0 || frameCount > kMaxGrainFrames) {
        return false;
    }

    std::lock_guard<std::mutex> lock(queueMutex_);
    while (queue_.size() >= kMaxQueuedAudioGrains) {
        queue_.pop_front();
    }
    AudioGrainPacket pkt;
    pkt.frameCount = frameCount;
    pkt.enqueuedUs = nowUs();
    const size_t sampleCount = static_cast<size_t>(frameCount) * 2u;
    pkt.samples.assign(stereoSamples, stereoSamples + sampleCount);
    queue_.push_back(std::move(pkt));
    return true;
}

void AudioFrameServer::runLoop() {
    int clientFd = -1;
    uint64_t acceptUs = 0;
    uint8_t ackBuf[8] {};
    size_t ackGot = 0;
    bool hasAckSeq = false;
    uint32_t lastAckSeq = 0;
    bool hasIdleSeq = false;
    uint32_t lastIdleSeq = 0;
    uint64_t lastPsakUs = 0;
    uint64_t lastPsaiUs = 0;
    bool pcmSentSinceLastAdvance = false;

    auto clockNow = [this]() -> uint64_t { return nowUs(); };

    auto dropClient = [&](const char* reason) {
        const uint64_t dropNowUs = nowUs();
        const int64_t psakAgeMs = (lastPsakUs > 0 && dropNowUs >= lastPsakUs)
            ? static_cast<int64_t>((dropNowUs - lastPsakUs) / 1000ULL) : -1;
        const int64_t psaiAgeMs = (lastPsaiUs > 0 && dropNowUs >= lastPsaiUs)
            ? static_cast<int64_t>((dropNowUs - lastPsaiUs) / 1000ULL) : -1;
        const bool hadPcmPending = pcmSentSinceLastAdvance;
        if (clientFd >= 0) {
            close(clientFd);
            clientFd = -1;
        }
        clientConnected_.store(false, std::memory_order_relaxed);
        clientHandshakeOk_.store(false, std::memory_order_relaxed);
        lastClientAckUs_.store(0, std::memory_order_relaxed);
        ackGot = 0;
        hasAckSeq = false;
        lastAckSeq = 0;
        hasIdleSeq = false;
        lastIdleSeq = 0;
        lastPsakUs = 0;
        lastPsaiUs = 0;
        pcmSentSinceLastAdvance = false;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            queue_.clear();
        }
        PSC_LOG_INFO("AUD-IPC", std::string("Foreground audio client dropped (") + reason +
                                " psakAgeMs=" + std::to_string(psakAgeMs) +
                                " psaiAgeMs=" + std::to_string(psaiAgeMs) +
                                " pcmPending=" + (hadPcmPending ? "1" : "0") +
                                "); resuming background AudioOut");
    };

    while (running_.load(std::memory_order_relaxed)) {
        pollfd pfds[2] {};
        nfds_t nfds = 0;
        int listenIdx = -1;
        int clientIdx = -1;
        if (listenFd_ >= 0) {
            listenIdx = static_cast<int>(nfds);
            pfds[nfds].fd = listenFd_;
            pfds[nfds].events = POLLIN;
            ++nfds;
        }
        if (clientFd >= 0) {
            clientIdx = static_cast<int>(nfds);
            pfds[nfds].fd = clientFd;
            pfds[nfds].events = POLLIN;
            ++nfds;
        }

        if (nfds > 0) {
            poll(pfds, nfds, 2);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        if (!running_.load(std::memory_order_relaxed)) {
            break;
        }

        if (listenIdx >= 0 && (pfds[listenIdx].revents & POLLIN) != 0) {
            const int newFd = accept(listenFd_, nullptr, nullptr);
            if (newFd >= 0) {
                if (!setNonBlocking(newFd)) {
                    close(newFd);
                } else {
                    if (clientFd >= 0) {
                        close(clientFd);
                    }
                    clientFd = newFd;
                    int nodelay = 1;
                    setsockopt(clientFd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
                    int sndBuf = 8192;
                    setsockopt(clientFd, SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));
                    acceptUs = nowUs();
                    ackGot = 0;
                    hasAckSeq = false;
                    lastAckSeq = 0;
                    hasIdleSeq = false;
                    lastIdleSeq = 0;
                    lastPsakUs = 0;
                    lastPsaiUs = 0;
                    pcmSentSinceLastAdvance = false;
                    clientHandshakeOk_.store(false, std::memory_order_relaxed);
                    lastClientAckUs_.store(0, std::memory_order_relaxed);
                    clientConnected_.store(true, std::memory_order_relaxed);
                    {
                        std::lock_guard<std::mutex> lock(queueMutex_);
                        queue_.clear();
                    }
                    PSC_LOG_INFO("AUD-IPC", "Foreground audio UI client accepted; awaiting playback ACK");
                    // Discard any stale poll revents belonging to the previous client FD (A1/M10).
                    continue;
                }
            }
        }

        if (clientFd < 0) {
            continue;
        }

        if (clientIdx >= 0 && (pfds[clientIdx].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            dropClient("socket hangup");
            continue;
        }
        bool clientFailed = false;
        while (clientFd >= 0) {
            const ssize_t n = recv(clientFd, ackBuf + ackGot, sizeof(ackBuf) - ackGot, 0);
            if (n > 0) {
                ackGot += static_cast<size_t>(n);
                if (ackGot == sizeof(ackBuf)) {
                    uint32_t magic = 0;
                    uint32_t seq = 0;
                    std::memcpy(&magic, ackBuf, sizeof(magic));
                    std::memcpy(&seq, ackBuf + 4, sizeof(seq));
                    ackGot = 0;
                    const uint64_t ackNowUs = nowUs();
                    if (magic == kAudioAckMagic) {
                        // First PSAK establishes baseline; subsequent PSAKs MUST advance (32-bit wrap safe) (A1).
                        if (!hasAckSeq || static_cast<int32_t>(seq - lastAckSeq) > 0) {
                            hasAckSeq = true;
                            lastAckSeq = seq;
                            lastPsakUs = ackNowUs;
                            pcmSentSinceLastAdvance = false;
                            lastClientAckUs_.store(ackNowUs, std::memory_order_relaxed);
                            clientHandshakeOk_.store(true, std::memory_order_relaxed);
                        }
                    } else if (magic == kAudioAckIdleMagic) {
                        // Silence liveness ACK cannot renew lease while active PCM is pending,
                        // and MUST advance its own 32-bit sequence counter (A1).
                        if (!pcmSentSinceLastAdvance &&
                            (!hasIdleSeq || static_cast<int32_t>(seq - lastIdleSeq) > 0)) {
                            hasIdleSeq = true;
                            lastIdleSeq = seq;
                            lastPsaiUs = ackNowUs;
                            lastClientAckUs_.store(ackNowUs, std::memory_order_relaxed);
                            clientHandshakeOk_.store(true, std::memory_order_relaxed);
                        }
                    } else {
                        clientFailed = true;
                        break;
                    }
                }
                continue;
            }
            if (n == 0) {
                clientFailed = true;
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            clientFailed = true;
            break;
        }
        if (clientFailed) {
            dropClient("EOF/bad ACK");
            continue;
        }

        const uint64_t curUs = nowUs();
        if (!clientHandshakeOk_.load(std::memory_order_relaxed)) {
            if (curUs >= acceptUs && (curUs - acceptUs) >= kHandshakeTimeoutUs) {
                dropClient("ACK handshake timeout");
            }
            continue;
        }
        const uint64_t lastAck = lastClientAckUs_.load(std::memory_order_relaxed);
        if (curUs >= lastAck && (curUs - lastAck) >= kAudioAckLeaseTimeoutUs) {
            dropClient("lease expired");
            continue;
        }

        AudioGrainPacket pkt;
        bool hasPkt = false;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            while (!queue_.empty()) {
                AudioGrainPacket cand = std::move(queue_.front());
                queue_.pop_front();
                // Drop expired grains so stalled transfers never burst stale audio (M10).
                if (curUs >= cand.enqueuedUs && (curUs - cand.enqueuedUs) > kMaxAudioGrainAgeUs) {
                    continue;
                }
                pkt = std::move(cand);
                hasPkt = true;
                break;
            }
        }
        if (!hasPkt) {
            continue;
        }

        const uint32_t hdr[2] { kAudioPacketMagic, pkt.frameCount };
        const size_t byteLen = pkt.samples.size() * sizeof(int16_t);
        const uint64_t deadlineUs = nowUs() + kSendBudgetUs;
        auto sendFn = [this]() -> uint64_t { return nowUs(); };
        (void)clockNow;
        const bool ok = sendWithBudgetUs(clientFd, reinterpret_cast<const uint8_t*>(hdr), sizeof(hdr), deadlineUs,
                                         clockFn_.load(std::memory_order_relaxed) ? clockFn_.load(std::memory_order_relaxed) : &defaultBridgeUs) &&
                        sendWithBudgetUs(clientFd, reinterpret_cast<const uint8_t*>(pkt.samples.data()), byteLen, deadlineUs,
                                         clockFn_.load(std::memory_order_relaxed) ? clockFn_.load(std::memory_order_relaxed) : &defaultBridgeUs);
        (void)sendFn;
        if (!ok) {
            dropClient("send backpressure");
        } else if (hasNonZeroSample(pkt.samples.data(), pkt.samples.size())) {
            pcmSentSinceLastAdvance = true;
        }
    }

    if (clientFd >= 0) {
        close(clientFd);
    }
    if (listenFd_ >= 0) {
        close(listenFd_);
        listenFd_ = -1;
    }
    clientConnected_.store(false, std::memory_order_relaxed);
    clientHandshakeOk_.store(false, std::memory_order_relaxed);
    lastClientAckUs_.store(0, std::memory_order_relaxed);
}

AudioFrameClient::~AudioFrameClient() {
    setActive(false, nullptr);
}

void AudioFrameClient::setActive(bool active, Ps4Audio* targetAudio, uint16_t port) {
    port_.store(port, std::memory_order_relaxed);
    targetAudio_.store(targetAudio, std::memory_order_relaxed);

    if (active) {
        if (active_.exchange(true)) {
            return;
        }
        if (!worker_.start([this]() { runLoop(); }, 256u * 1024u)) {
            active_.store(false);
        }
    } else {
        active_.store(false);
        if (worker_.joinable()) {
            worker_.join();
        }
        connected_.store(false);
    }
}

void AudioFrameClient::runLoop() {
    std::vector<int16_t> pcmBuf;
    pcmBuf.reserve(kMaxGrainFrames * 2u);

    while (active_.load(std::memory_order_relaxed)) {
        Ps4Audio* audio = targetAudio_.load(std::memory_order_relaxed);
        if (!audio || !audio->isPlaybackHealthy()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            continue;
        }

        if (!setNonBlocking(fd)) {
            close(fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            continue;
        }

        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port_.load(std::memory_order_relaxed));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

        int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (rc < 0) {
            if (errno != EINPROGRESS) {
                close(fd);
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                continue;
            }
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            timeval tv { 0, 300000 };
            rc = select(fd + 1, nullptr, &wfds, nullptr, &tv);
            if (rc <= 0) {
                close(fd);
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                continue;
            }
            int soErr = 0;
            socklen_t soLen = sizeof(soErr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &soLen) < 0 || soErr != 0) {
                close(fd);
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                continue;
            }
        }

        int nodelay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        int rcvBuf = 8192;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

        uint64_t lastProgress = audio->playbackProgress();
        uint64_t lastLiveness = audio->playbackLiveness();
        bool receivedPcmSinceAck = false;
        if (!sendAckPacket(fd, kAudioAckIdleMagic, static_cast<uint32_t>(lastLiveness))) {
            close(fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            continue;
        }
        uint64_t lastAckSentUs = defaultBridgeUs();

        connected_.store(true, std::memory_order_relaxed);
        PSC_LOG_INFO("AUD-IPC", "Connected to daemon foreground audio relay (PSAK active)");

        uint8_t hdrBytes[8] {};
        size_t hdrGot = 0;
        size_t bodyBytesExpected = 0;
        size_t bodyGot = 0;
        bool readingBody = false;

        while (active_.load(std::memory_order_relaxed)) {
            audio = targetAudio_.load(std::memory_order_relaxed);
            if (!audio || !audio->isPlaybackHealthy()) {
                break;
            }

            pollfd pfd {};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int prc = poll(&pfd, 1, 15);
            if (prc < 0 && errno != EINTR) {
                break;
            }
            if (prc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                break;
            }

            bool fatal = false;
            if (prc > 0 && (pfd.revents & POLLIN) != 0) {
                while (active_.load(std::memory_order_relaxed)) {
                    if (!readingBody) {
                        const ssize_t n = recv(fd, hdrBytes + hdrGot, sizeof(hdrBytes) - hdrGot, 0);
                        if (n > 0) {
                            hdrGot += static_cast<size_t>(n);
                            if (hdrGot == sizeof(hdrBytes)) {
                                uint32_t hdr[2] {};
                                std::memcpy(hdr, hdrBytes, sizeof(hdr));
                                hdrGot = 0;
                                if (hdr[0] != kAudioPacketMagic || hdr[1] == 0 || hdr[1] > kMaxGrainFrames) {
                                    fatal = true;
                                    break;
                                }
                                const size_t sampleCount = static_cast<size_t>(hdr[1]) * 2u;
                                pcmBuf.resize(sampleCount);
                                bodyBytesExpected = sampleCount * sizeof(int16_t);
                                bodyGot = 0;
                                readingBody = true;
                            }
                            continue;
                        }
                        if (n == 0) {
                            fatal = true;
                            break;
                        }
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        fatal = true;
                        break;
                    } else {
                        uint8_t* dst = reinterpret_cast<uint8_t*>(pcmBuf.data());
                        const ssize_t n = recv(fd, dst + bodyGot, bodyBytesExpected - bodyGot, 0);
                        if (n > 0) {
                            bodyGot += static_cast<size_t>(n);
                            if (bodyGot == bodyBytesExpected) {
                                if (!audio->writeRawStereoSamples(pcmBuf.data(), pcmBuf.size())) {
                                    fatal = true;
                                    break;
                                }
                                if (hasNonZeroSample(pcmBuf.data(), pcmBuf.size())) {
                                    receivedPcmSinceAck = true;
                                }
                                readingBody = false;
                                bodyGot = 0;
                                bodyBytesExpected = 0;
                            }
                            continue;
                        }
                        if (n == 0) {
                            fatal = true;
                            break;
                        }
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        fatal = true;
                        break;
                    }
                }
            }
            if (fatal) {
                break;
            }

            const uint64_t curUs = defaultBridgeUs();
            if ((curUs - lastAckSentUs) >= kClientAckIntervalUs) {
                const uint64_t progress = audio->playbackProgress();
                const uint64_t liveness = audio->playbackLiveness();
                if (progress != lastProgress) {
                    lastProgress = progress;
                    receivedPcmSinceAck = false;
                    if (!sendAckPacket(fd, kAudioAckMagic, static_cast<uint32_t>(progress))) {
                        break;
                    }
                    lastAckSentUs = curUs;
                } else if (!receivedPcmSinceAck && liveness != lastLiveness) {
                    lastLiveness = liveness;
                    if (!sendAckPacket(fd, kAudioAckIdleMagic, static_cast<uint32_t>(liveness))) {
                        break;
                    }
                    lastAckSentUs = curUs;
                } else {
                    break;
                }
            }
        }

        connected_.store(false, std::memory_order_relaxed);
        close(fd);

        if (active_.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
}

}  // namespace pscordia
