#pragma once

#include "pscordia/core/thread_util.hpp"
#include "pscordia/discord/models.hpp"

#include <SDL.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pscordia {

/**
 * Descarga asíncrona y caché LRU real acotada de imágenes adjuntas en el chat.
 * - Solo HTTPS hacia hosts CDN/media oficiales de Discord, sin redirects ni fallback TLS.
 * - Presupuesto estricto en bytes y texturas para proteger la RAM de PS4.
 * - In-flight tracking limpio: solicitudes rechazadas, descartadas o fallidas nunca quedan bloqueadas.
 */
class ChatImageCache {
public:
    static constexpr size_t kMaxDownloadBytes = 2u * 1024u * 1024u;
    static constexpr int kMaxDisplayW = 480;
    static constexpr int kMaxDisplayH = 320;
    static constexpr size_t kMaxPendingJobs = 32;
    static constexpr size_t kMaxReadyItems = 12;
    static constexpr size_t kMaxReadyBytes = 8u * 1024u * 1024u;
    static constexpr size_t kMaxCachedTextures = 32;
    static constexpr size_t kMaxCachedTextureBytes = 16u * 1024u * 1024u;
    static constexpr size_t kMaxTrackedKeys = 256;
    static constexpr int64_t kFailureTtlMs = 30000;

    struct TextureView {
        SDL_Texture* texture = nullptr;
        int width = 0;
        int height = 0;
    };

    ChatImageCache() = default;
    ~ChatImageCache();

    ChatImageCache(const ChatImageCache&) = delete;
    ChatImageCache& operator=(const ChatImageCache&) = delete;

    void start(bool verifyTls);
    void shutdown();

    void request(const MessageAttachment& att);
    void pumpUploads(SDL_Renderer* renderer);
    TextureView get(const std::string& key) const;
    bool hasFailed(const std::string& key) const;

private:
    friend struct ChatImageCacheTestAccess;

    struct PendingJob {
        std::string key;
        std::string url;
    };

    struct FailedEntry {
        std::string url;
        int64_t failedAtMs = 0;
    };

    struct ReadyImage {
        std::string key;
        std::string url;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> rgba;
    };

    struct TextureEntry {
        SDL_Texture* texture = nullptr;
        int width = 0;
        int height = 0;
        size_t bytes = 0;
        std::list<std::string>::iterator lruIt;
    };

    static bool decodeImageBytes(const std::vector<uint8_t>& body,
                                 int maxW,
                                 int maxH,
                                 int& outW,
                                 int& outH,
                                 std::vector<uint8_t>& outRgba);

    void workerLoop();
    void markFailed(const std::string& key, const std::string& url);
    void clearInFlight(const std::string& key);
    void evictBeforeAlloc(size_t neededBytes, const std::string& replaceKey);

    bool verifyTls_ = true;
    std::atomic<bool> running_{false};
    LargeStackThread worker_;

    mutable std::mutex reqMutex_;
    std::deque<PendingJob> pendingJobs_;
    std::unordered_set<std::string> inFlightKeys_;
    std::unordered_map<std::string, FailedEntry> failedEntries_;
    std::deque<std::string> failedOrder_;

    std::mutex readyMutex_;
    std::deque<ReadyImage> readyQueue_;
    size_t readyBytes_ = 0;

    mutable std::list<std::string> lruOrder_;
    mutable std::unordered_map<std::string, TextureEntry> textures_;
    size_t totalTextureBytes_ = 0;
};

}  // namespace pscordia
