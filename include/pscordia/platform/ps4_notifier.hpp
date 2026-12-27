#pragma once

#include "pscordia/core/thread_util.hpp"

#include <atomic>
#include <deque>
#include <mutex>
#include <string>

namespace pscordia {

/**
 * Native PS4 system notification toast service (sceKernelSendNotificationRequest).
 * Downloads & caches sender PNG avatars under /data/pscordia/avatars/ on a background
 * thread so incoming DMs and @mentions display real Discord profile pictures over games.
 */
class Ps4Notifier {
public:
    Ps4Notifier() = default;
    ~Ps4Notifier();

    Ps4Notifier(const Ps4Notifier&) = delete;
    Ps4Notifier& operator=(const Ps4Notifier&) = delete;

    void start(bool verifyTls);
    void stop();
    void updateVerifyTls(bool verifyTls);

    void notifyDiscordMessage(const std::string& authorId,
                              const std::string& authorName,
                              const std::string& authorAvatar,
                              const std::string& content);

private:
    struct Job {
        std::string authorId;
        std::string authorName;
        std::string authorAvatar;
        std::string content;
    };

    void workerLoop();

    static constexpr int64_t kMinNotifyIntervalMs = 1500;
    static constexpr size_t kMaxPendingJobs = 8;

    std::atomic<bool> running_{false};
    std::atomic<bool> verifyTls_{true};
    std::mutex queueMutex_;
    std::deque<Job> queue_;
    int64_t lastNotifyMs_ = 0;
    LargeStackThread worker_;
};

}  // namespace pscordia
