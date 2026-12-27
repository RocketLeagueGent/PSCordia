#include "pscordia/platform/ps4_notifier.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>
#include <unistd.h>

#ifdef __PS4__
#include <orbis/libkernel.h>
#endif

namespace pscordia {

namespace {

int64_t nowNotifMs() {
#ifdef __PS4__
    struct timespec ts {};
    if (clock_gettime(4 /* FreeBSD/Orbis CLOCK_MONOTONIC */, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec / 1000000L);
    }
#endif
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

#ifdef __PS4__
static_assert(sizeof(OrbisNotificationRequest) == 3120, "Unexpected OrbisNotificationRequest size");
static_assert(offsetof(OrbisNotificationRequest, targetId) == 16, "Unexpected targetId offset");
static_assert(offsetof(OrbisNotificationRequest, useIconImageUri) == 44, "Unexpected useIconImageUri offset");
static_assert(offsetof(OrbisNotificationRequest, message) == 45, "Unexpected message offset");
static_assert(offsetof(OrbisNotificationRequest, iconUri) == 1069, "Unexpected iconUri offset");

using SendNotifFn = int32_t (*)(int32_t, OrbisNotificationRequest*, size_t, int32_t);

SendNotifFn resolveSendNotificationFn() {
    static SendNotifFn cached = nullptr;
    static bool attempted = false;
    if (attempted) {
        return cached;
    }
    attempted = true;

    static constexpr int32_t kKnownHandles[] = { 0x2001, 1, 2 };
    for (int32_t h : kKnownHandles) {
        void* sym = nullptr;
        if (sceKernelDlsym(h, "sceKernelSendNotificationRequest", &sym) >= 0 && sym) {
            cached = reinterpret_cast<SendNotifFn>(sym);
            PSC_LOG_INFO("NOTIF", "Resolved sceKernelSendNotificationRequest from preload handle");
            return cached;
        }
    }

    static const char* kKernelSprxs[] = {
        "/system/common/lib/libkernel_sys.sprx",
        "libkernel_sys.sprx",
        "/system/common/lib/libkernel.sprx",
        "libkernel.sprx",
    };
    for (const char* path : kKernelSprxs) {
        const int32_t mod = static_cast<int32_t>(
            sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, nullptr));
        if (mod >= 0) {
            void* sym = nullptr;
            if (sceKernelDlsym(mod, "sceKernelSendNotificationRequest", &sym) >= 0 && sym) {
                cached = reinterpret_cast<SendNotifFn>(sym);
                PSC_LOG_INFO("NOTIF", std::string("Resolved sceKernelSendNotificationRequest from ") + path);
                return cached;
            }
        }
    }

    PSC_LOG_WARN("NOTIF", "sceKernelSendNotificationRequest unavailable");
    return nullptr;
}

constexpr const char* kFallbackIconUri = "cxml://psnotification/tex_icon_system";

std::string sanitizeDigits(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (std::isdigit(c)) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string sanitizeToken(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (std::isalnum(c) || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string cleanTextPreview(const std::string& raw, size_t maxLen) {
    std::string expanded;
    expanded.reserve(raw.size());
    for (size_t i = 0; i < raw.size();) {
        if (raw[i] == '<' && i + 3 < raw.size() && (raw[i + 1] == ':' || (raw[i + 1] == 'a' && raw[i + 2] == ':'))) {
            const size_t close = raw.find('>', i + 1);
            if (close != std::string::npos && (close - i) <= 64) {
                const std::string inner = raw.substr(i + 1, close - i - 1);
                const size_t p1 = inner.find(':');
                const size_t p2 = (p1 != std::string::npos) ? inner.find(':', p1 + 1) : std::string::npos;
                if (p2 != std::string::npos && p2 > p1 + 1) {
                    expanded += ":" + inner.substr(p1 + 1, p2 - p1 - 1) + ":";
                    i = close + 1;
                    continue;
                }
            }
        }
        const char ch = raw[i++];
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            if (expanded.empty() || expanded.back() != ' ') {
                expanded.push_back(' ');
            }
        } else {
            expanded.push_back(ch);
        }
    }
    while (!expanded.empty() && expanded.back() == ' ') {
        expanded.pop_back();
    }
    if (expanded.size() > maxLen && maxLen > 3) {
        size_t cut = maxLen - 3;
        while (cut > 0 && (static_cast<unsigned char>(expanded[cut]) & 0xC0u) == 0x80u) {
            --cut;
        }
        expanded.resize(cut);
        expanded += "...";
    }
    return expanded;
}

std::string buildDiscordAvatarIconUri(const std::string& authorId,
                                        const std::string& authorAvatar) {
    const std::string safeId = sanitizeDigits(authorId);
    const std::string safeHash = sanitizeToken(authorAvatar);
    if (!safeId.empty() && !safeHash.empty()) {
        return "https://cdn.discordapp.com/avatars/" + safeId + "/" + safeHash + ".png?size=128";
    }
    if (!safeId.empty()) {
        const uint64_t uid = std::strtoull(safeId.c_str(), nullptr, 10);
        const unsigned idx = static_cast<unsigned>((uid >> 22) % 6ULL);
        return "https://cdn.discordapp.com/embed/avatars/" + std::to_string(idx) + ".png";
    }
    return kFallbackIconUri;
}
#endif

}  // namespace

Ps4Notifier::~Ps4Notifier() {
    stop();
}

void Ps4Notifier::start(bool /*verifyTls*/) {
    // SceShellUI fetches HTTPS iconUri in system context; verifyTls is unused here (B1).
    if (running_.exchange(true)) {
        return;
    }
    if (!worker_.start([this]() { workerLoop(); }, 256u * 1024u)) {
        running_.store(false);
        PSC_LOG_WARN("NOTIF", "Failed to start Ps4Notifier worker thread");
    }
}

void Ps4Notifier::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard<std::mutex> lk(queueMutex_);
    queue_.clear();
}

void Ps4Notifier::updateVerifyTls(bool /*verifyTls*/) {}

void Ps4Notifier::notifyDiscordMessage(const std::string& authorId,
                                       const std::string& authorName,
                                       const std::string& authorAvatar,
                                       const std::string& content) {
    if (!running_.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard<std::mutex> lk(queueMutex_);
    const int64_t nowMs = nowNotifMs();
    if (lastNotifyMs_ > 0 && nowMs >= lastNotifyMs_ && (nowMs - lastNotifyMs_) < kMinNotifyIntervalMs) {
        return;
    }
    lastNotifyMs_ = nowMs;
    if (queue_.size() >= kMaxPendingJobs) {
        queue_.pop_front();
    }
    queue_.push_back(Job{authorId, authorName, authorAvatar, content});
}

void Ps4Notifier::workerLoop() {
#ifdef __PS4__
    bool loggedFirstOk = false;

    while (running_.load(std::memory_order_relaxed)) {
        Job job;
        bool hasJob = false;
        {
            std::lock_guard<std::mutex> lk(queueMutex_);
            if (!queue_.empty()) {
                job = std::move(queue_.front());
                queue_.pop_front();
                hasJob = true;
            }
        }
        if (!hasJob) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        SendNotifFn sendFn = resolveSendNotificationFn();
        if (!sendFn) {
            continue;
        }

        const std::string iconUri = buildDiscordAvatarIconUri(job.authorId, job.authorAvatar);

        std::string cleanAuthor = cleanTextPreview(job.authorName.empty() ? "Discord" : job.authorName, 40);
        std::string cleanPreview = cleanTextPreview(job.content.empty() ? "[Adjunto]" : job.content, 110);

        OrbisNotificationRequest req {};
        req.type = OrbisNotificationRequestType::NotificationRequest;
        req.unk3 = 0;
        req.useIconImageUri = 1;
        req.targetId = -1;
        std::snprintf(req.message, sizeof(req.message), "Discord · %s\n%s",
                      cleanAuthor.c_str(), cleanPreview.c_str());
        std::snprintf(req.iconUri, sizeof(req.iconUri), "%s", iconUri.c_str());

        const int32_t rc = sendFn(0, &req, sizeof(req), 0);
        if (rc < 0) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "sceKernelSendNotificationRequest failed rc=0x%08X",
                          static_cast<unsigned>(rc));
            PSC_LOG_WARN("NOTIF", buf);
        } else if (!loggedFirstOk) {
            loggedFirstOk = true;
            PSC_LOG_INFO("NOTIF", "Sent native PS4 notification toast (icon=" + iconUri + ")");
        }
    }
#else
    while (running_.load(std::memory_order_relaxed)) {
        {
            std::lock_guard<std::mutex> lk(queueMutex_);
            queue_.clear();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
#endif
}

}  // namespace pscordia
