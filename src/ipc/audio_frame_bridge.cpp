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

constexpr size_t kMaxQueuedAudioGrains = 12;
constexpr uint32_t kMaxGrainFrames = 1024;
constexpr int kSendBudgetMs = 100;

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

bool sendWithBudget(int fd, const uint8_t* data, size_t len, int64_t deadlineMs) {
    size_t sent = 0;
    while (sent < len) {
        const int64_t remaining = deadlineMs - nowBridgeMs();
        if (remaining <= 0) {
            return false;
        }
        const int waitMs = static_cast<int>(std::min<int64_t>(remaining, 80));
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

bool recvExact(int fd, uint8_t* dst, size_t len, const std::atomic<bool>& activeFlag) {
    size_t got = 0;
    while (got < len && activeFlag.load(std::memory_order_relaxed)) {
        const ssize_t n = recv(fd, dst + got, len - got, 0);
        if (n > 0) {
            got += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) {
            return false;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (!activeFlag.load(std::memory_order_relaxed)) {
                return false;
            }
            continue;
        }
        return false;
    }
    return got == len;
}

}  // namespace

AudioFrameServer::~AudioFrameServer() {
    stop();
}

bool AudioFrameServer::start(uint16_t port) {
    if (running_.exchange(true)) {
        return true;
    }
    port_ = port;

    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) {
        running_.store(false);
        return false;
    }

    int opt = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    const int fl = fcntl(listenFd_, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(listenFd_, F_SETFL, fl | O_NONBLOCK);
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
    if (!running_.exchange(false)) {
        return;
    }
    if (listenFd_ >= 0) {
        close(listenFd_);
        listenFd_ = -1;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    clientConnected_.store(false);
    std::lock_guard<std::mutex> lock(queueMutex_);
    queue_.clear();
}

bool AudioFrameServer::publishStereoGrain(const int16_t* stereoSamples, uint32_t frameCount) {
    if (!running_.load(std::memory_order_relaxed) || !hasClient() ||
        !stereoSamples || frameCount == 0 || frameCount > kMaxGrainFrames) {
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

    while (running_.load(std::memory_order_relaxed)) {
        if (listenFd_ >= 0) {
            const int newFd = accept(listenFd_, nullptr, nullptr);
            if (newFd >= 0) {
                if (clientFd >= 0) {
                    close(clientFd);
                }
                clientFd = newFd;
                int nodelay = 1;
                setsockopt(clientFd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
                const int cfl = fcntl(clientFd, F_GETFL, 0);
                if (cfl >= 0) {
                    fcntl(clientFd, F_SETFL, cfl | O_NONBLOCK);
                }
                clientConnected_.store(true, std::memory_order_relaxed);
                PSC_LOG_INFO("AUD-IPC", "Foreground audio UI client connected");
            }
        }

        if (clientFd < 0) {
            clientConnected_.store(false, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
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
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            continue;
        }

        const uint32_t hdr[2] { kAudioPacketMagic, pkt.frameCount };
        const size_t byteLen = pkt.samples.size() * sizeof(int16_t);
        const int64_t deadlineMs = nowBridgeMs() + kSendBudgetMs;
        const bool ok = sendWithBudget(clientFd, reinterpret_cast<const uint8_t*>(hdr), sizeof(hdr), deadlineMs) &&
                        sendWithBudget(clientFd, reinterpret_cast<const uint8_t*>(pkt.samples.data()), byteLen, deadlineMs);
        if (!ok) {
            close(clientFd);
            clientFd = -1;
            clientConnected_.store(false, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(queueMutex_);
            queue_.clear();
            PSC_LOG_INFO("AUD-IPC", "Foreground audio UI client disconnected; resuming background AudioOut");
        }
    }

    clientConnected_.store(false, std::memory_order_relaxed);
    if (clientFd >= 0) {
        close(clientFd);
    }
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
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            continue;
        }

        const int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) {
            fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        }

        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port_.load(std::memory_order_relaxed));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

        int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (rc < 0) {
            if (errno != EINPROGRESS) {
                close(fd);
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                continue;
            }
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            timeval tv { 0, 400000 };
            rc = select(fd + 1, nullptr, &wfds, nullptr, &tv);
            if (rc <= 0) {
                close(fd);
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                continue;
            }
            int soErr = 0;
            socklen_t soLen = sizeof(soErr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &soLen) < 0 || soErr != 0) {
                close(fd);
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                continue;
            }
        }

        if (fl >= 0) {
            fcntl(fd, F_SETFL, fl);
        }
        int nodelay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        timeval rtv { 0, 250000 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));

        connected_.store(true, std::memory_order_relaxed);
        PSC_LOG_INFO("AUD-IPC", "Connected to daemon foreground audio relay");

        while (active_.load(std::memory_order_relaxed)) {
            uint32_t hdr[2] {};
            if (!recvExact(fd, reinterpret_cast<uint8_t*>(hdr), sizeof(hdr), active_)) {
                break;
            }
            if (hdr[0] != kAudioPacketMagic || hdr[1] == 0 || hdr[1] > kMaxGrainFrames) {
                break;
            }
            const size_t sampleCount = static_cast<size_t>(hdr[1]) * 2u;
            pcmBuf.resize(sampleCount);
            if (!recvExact(fd, reinterpret_cast<uint8_t*>(pcmBuf.data()), sampleCount * sizeof(int16_t), active_)) {
                break;
            }
            Ps4Audio* audio = targetAudio_.load(std::memory_order_relaxed);
            if (audio) {
                audio->writeRawStereoSamples(pcmBuf.data(), sampleCount);
            }
        }

        connected_.store(false, std::memory_order_relaxed);
        close(fd);

        if (active_.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        }
    }
}

}  // namespace pscordia
