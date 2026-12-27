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
constexpr int kSendBudgetMs = 80;
constexpr int64_t kHandshakeTimeoutMs = 250;
constexpr int64_t kClientAckIntervalMs = 25;

int64_t nowBridgeMs() {
#ifdef __PS4__
    struct timespec ts {};
    if (clock_gettime(4 /* FreeBSD/Orbis CLOCK_MONOTONIC */, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec / 1000000L);
    }
#endif
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool setNonBlocking(int fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) {
        return false;
    }
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

bool sendWithBudget(int fd, const uint8_t* data, size_t len, int64_t deadlineMs) {
    size_t sent = 0;
    while (sent < len) {
        const int64_t remaining = deadlineMs - nowBridgeMs();
        if (remaining <= 0) {
            return false;
        }
        const int waitMs = static_cast<int>(std::min<int64_t>(remaining, 40));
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

bool sendAckPacket(int fd, uint32_t beat) {
    const uint32_t ack[2] { kAudioAckMagic, beat };
    const uint8_t* p = reinterpret_cast<const uint8_t*>(ack);
    size_t sent = 0;
    const int64_t deadlineMs = nowBridgeMs() + 40;
    while (sent < sizeof(ack)) {
        const ssize_t n = send(fd, p + sent, sizeof(ack) - sent, 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (nowBridgeMs() >= deadlineMs) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

}  // namespace

AudioFrameServer::~AudioFrameServer() {
    stop();
}

bool AudioFrameServer::hasClient() const {
    if (!running_.load(std::memory_order_relaxed) ||
        !clientConnected_.load(std::memory_order_relaxed) ||
        !clientHandshakeOk_.load(std::memory_order_relaxed)) {
        return false;
    }
    const int64_t lastAck = lastClientAckMs_.load(std::memory_order_relaxed);
    const int64_t age = nowBridgeMs() - lastAck;
    return age >= 0 && age <= kAudioAckLeaseTimeoutMs;
}

bool AudioFrameServer::start(uint16_t port) {
    if (running_.exchange(true)) {
        return true;
    }
    port_ = port;
    clientConnected_.store(false, std::memory_order_relaxed);
    clientHandshakeOk_.store(false, std::memory_order_relaxed);
    lastClientAckMs_.store(0, std::memory_order_relaxed);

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
    addr.sin_port = htons(port_);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(listenFd_, 2) < 0) {
        close(listenFd_);
        listenFd_ = -1;
        running_.store(false);
        return false;
    }

    if (!worker_.start([this]() { runLoop(); }, 256u * 1024u)) {
        close(listenFd_);
        listenFd_ = -1;
        running_.store(false);
        return false;
    }
    PSC_LOG_INFO("AUD-IPC", "AudioFrameServer listening on 127.0.0.1:" + std::to_string(port_));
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
    const size_t sampleCount = static_cast<size_t>(frameCount) * 2u;
    pkt.samples.assign(stereoSamples, stereoSamples + sampleCount);
    queue_.push_back(std::move(pkt));
    return true;
}

void AudioFrameServer::runLoop() {
    int clientFd = -1;
    int64_t acceptMs = 0;
    uint8_t ackBuf[8] {};
    size_t ackGot = 0;

    auto dropClient = [&](const char* reason) {
        if (clientFd >= 0) {
            close(clientFd);
            clientFd = -1;
        }
        clientConnected_.store(false, std::memory_order_relaxed);
        clientHandshakeOk_.store(false, std::memory_order_relaxed);
        lastClientAckMs_.store(0, std::memory_order_relaxed);
        ackGot = 0;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            queue_.clear();
        }
        PSC_LOG_INFO("AUD-IPC", std::string("Foreground audio client dropped (") + reason +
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
            poll(pfds, nfds, 4);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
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
                    acceptMs = nowBridgeMs();
                    ackGot = 0;
                    clientHandshakeOk_.store(false, std::memory_order_relaxed);
                    lastClientAckMs_.store(0, std::memory_order_relaxed);
                    clientConnected_.store(true, std::memory_order_relaxed);
                    {
                        std::lock_guard<std::mutex> lock(queueMutex_);
                        queue_.clear();
                    }
                    PSC_LOG_INFO("AUD-IPC", "Foreground audio UI client accepted; awaiting playback ACK");
                }
            }
        }

        if (clientFd < 0) {
            continue;
        }

        // Drain incoming PSAK heartbeat ACKs continuously (independent of silence/audio).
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
                    std::memcpy(&magic, ackBuf, sizeof(magic));
                    ackGot = 0;
                    if (magic == kAudioAckMagic) {
                        lastClientAckMs_.store(nowBridgeMs(), std::memory_order_relaxed);
                        clientHandshakeOk_.store(true, std::memory_order_relaxed);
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

        const int64_t nowMs = nowBridgeMs();
        if (!clientHandshakeOk_.load(std::memory_order_relaxed)) {
            if ((nowMs - acceptMs) > kHandshakeTimeoutMs) {
                dropClient("ACK handshake timeout");
            }
            continue;
        }
        const int64_t ackAge = nowMs - lastClientAckMs_.load(std::memory_order_relaxed);
        if (ackAge > kAudioAckLeaseTimeoutMs) {
            dropClient("lease expired");
            continue;
        }

        AudioGrainPacket pkt;
        bool hasPkt = false;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            if (!queue_.empty()) {
                pkt = std::move(queue_.front());
                queue_.pop_front();
                hasPkt = true;
            }
        }
        if (!hasPkt) {
            continue;
        }

        const uint32_t hdr[2] { kAudioPacketMagic, pkt.frameCount };
        const size_t byteLen = pkt.samples.size() * sizeof(int16_t);
        const int64_t deadlineMs = nowBridgeMs() + kSendBudgetMs;
        const bool ok = sendWithBudget(clientFd, reinterpret_cast<const uint8_t*>(hdr), sizeof(hdr), deadlineMs) &&
                        sendWithBudget(clientFd, reinterpret_cast<const uint8_t*>(pkt.samples.data()), byteLen, deadlineMs);
        if (!ok) {
            dropClient("send backpressure");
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
    lastClientAckMs_.store(0, std::memory_order_relaxed);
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

        uint64_t lastBeat = audio->playbackHeartbeat();
        int stagnantIntervals = 0;
        if (!sendAckPacket(fd, static_cast<uint32_t>(lastBeat))) {
            close(fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            continue;
        }
        int64_t lastAckSentMs = nowBridgeMs();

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
                                audio->writeRawStereoSamples(pcmBuf.data(), pcmBuf.size());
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

            const int64_t nowMs = nowBridgeMs();
            if ((nowMs - lastAckSentMs) >= kClientAckIntervalMs) {
                const uint64_t beat = audio->playbackHeartbeat();
                if (beat == lastBeat) {
                    ++stagnantIntervals;
                    if (stagnantIntervals > 2) {
                        break;
                    }
                } else {
                    stagnantIntervals = 0;
                    lastBeat = beat;
                }
                if (!sendAckPacket(fd, static_cast<uint32_t>(beat))) {
                    break;
                }
                lastAckSentMs = nowMs;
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
