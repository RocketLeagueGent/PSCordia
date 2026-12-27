#pragma once

#include "pscordia/core/thread_util.hpp"
#include "pscordia/discord/models.hpp"

#include <SDL.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pscordia {

/**
 * Descarga asíncrona y caché LRU acotada de imágenes adjuntas en el chat.
 * - Permite exclusivamente HTTPS hacia hosts CDN/media oficiales de Discord (sin redirects).
 * - Presupuesto estricto en bytes y cantidad de texturas para proteger la RAM de PS4.
 * - Solo corre en pscordia_ui usando libcurl + libpng (+ FFmpeg fallback para JPEG/WebP/GIF en PS4).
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
    struct PendingJob {
        std::string key;
        std::string url;
    };

    struct ReadyImage {
        std::string key;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> rgba;
    };

    struct TextureEntry {
        SDL_Texture* texture = nullptr;
        int width = 0;
        int height = 0;
        size_t bytes = 0;
    };

    void workerLoop();
    void markFailed(const std::string& key);

    bool verifyTls_ = true;
    std::atomic<bool> running_{false};
    LargeStackThread worker_;

    mutable std::mutex reqMutex_;
    std::deque<PendingJob> pendingJobs_;
    std::unordered_set<std::string> requestedKeys_;
    std::deque<std::string> requestedOrder_;
    std::unordered_set<std::string> failedKeys_;
    std::deque<std::string> failedOrder_;

    std::mutex readyMutex_;
    std::deque<ReadyImage> readyQueue_;
    size_t readyBytes_ = 0;

    std::unordered_map<std::string, TextureEntry> textures_;
    std::deque<std::string> lruOrder_;
    size_t totalTextureBytes_ = 0;
};

}  // namespace pscordia
