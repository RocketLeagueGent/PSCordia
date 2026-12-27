#include "pscordia/platform/ps4_notifier.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <fstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef __PS4__
#include <orbis/libkernel.h>
#endif

namespace pscordia {

namespace {

int64_t nowNotifMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

#ifdef __PS4__
static_assert(sizeof(OrbisNotificationRequest) == 3120, "Unexpected OrbisNotificationRequest size");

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

constexpr const char* kAvatarsDir = "/data/pscordia/avatars";
constexpr const char* kFallbackIconUri = "cxml://psnotification/tex_icon_system";
constexpr size_t kMaxAvatarBytes = 256u * 1024u;

size_t curlWriteAvatar(char* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t total = size * nmemb;
    auto* vec = static_cast<std::vector<uint8_t>*>(userdata);
    if (!vec || vec->size() + total > kMaxAvatarBytes) {
        return 0;
    }
    vec->insert(vec->end(), reinterpret_cast<uint8_t*>(ptr), reinterpret_cast<uint8_t*>(ptr) + total);
    return total;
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

std::string ensureAvatarOnDisk(const std::string& authorId,
                               const std::string& authorAvatar,
                               bool verifyTls,
                               const std::string& caPath) {
    const std::string safeId = sanitizeToken(authorId);
    const std::string safeHash = sanitizeToken(authorAvatar);
    if (safeId.empty() || safeHash.empty()) {
        return {};
    }

    mkdir(kDefaultDataDir, 0777);
    mkdir(kAvatarsDir, 0777);

    const std::string finalPath = std::string(kAvatarsDir) + "/" + safeId + "_" + safeHash + ".png";
    struct stat st {};
    if (stat(finalPath.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 64) {
        return "file://" + finalPath;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        return {};
    }
    const std::string url = "https://cdn.discordapp.com/avatars/" + safeId + "/" + safeHash + ".png?size=128";
    std::vector<uint8_t> body;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "PSCordia/0.1");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curlWriteAvatar);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (!verifyTls) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    } else if (!caPath.empty()) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, caPath.c_str());
    }

    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK || httpCode != 200 || body.size() < 64) {
        return {};
    }
    if (body[0] != 0x89u || body[1] != 'P' || body[2] != 'N' || body[3] != 'G') {
        return {};
    }

    const std::string tmpPath = finalPath + ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return {};
        }
        out.write(reinterpret_cast<const char*>(body.data()), static_cast<std::streamsize>(body.size()));
        if (!out.good()) {
            unlink(tmpPath.c_str());
            return {};
        }
    }
    if (rename(tmpPath.c_str(), finalPath.c_str()) != 0) {
        unlink(tmpPath.c_str());
        return {};
    }
    return "file://" + finalPath;
}
#endif

}  // namespace

Ps4Notifier::~Ps4Notifier() {
    stop();
}

void Ps4Notifier::start(bool verifyTls) {
    verifyTls_.store(verifyTls, std::memory_order_relaxed);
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

void Ps4Notifier::updateVerifyTls(bool verifyTls) {
    verifyTls_.store(verifyTls, std::memory_order_relaxed);
}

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
    const std::string caPath = resolveCaBundlePath();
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

        std::string iconUri = ensureAvatarOnDisk(
            job.authorId, job.authorAvatar, verifyTls_.load(std::memory_order_relaxed), caPath);
        if (iconUri.empty()) {
            iconUri = kFallbackIconUri;
        }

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
