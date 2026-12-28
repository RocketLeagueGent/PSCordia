#include "pscordia/ui/chat_image_cache.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/discord/curl_tls.hpp"
#include "pscordia/ui/chat_image_util.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <curl/curl.h>
#include <memory>
#include <thread>

#if PSCORDIA_ENABLE_VIDEO
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#endif

namespace pscordia {

namespace {

int64_t nowMonotonicMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

size_t curlWriteBounded(char* ptr, size_t size, size_t nmemb, void* userdata) {
    try {
        const size_t total = size * nmemb;
        auto* vec = static_cast<std::vector<uint8_t>*>(userdata);
        if (!vec || total > ChatImageCache::kMaxDownloadBytes ||
            vec->size() > ChatImageCache::kMaxDownloadBytes - total) {
            return 0;
        }
        vec->insert(vec->end(), reinterpret_cast<uint8_t*>(ptr), reinterpret_cast<uint8_t*>(ptr) + total);
        return total;
    } catch (...) {
        return 0;
    }
}

int curlProgressAbortCb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* running = static_cast<const std::atomic<bool>*>(clientp);
    return (running && !running->load(std::memory_order_relaxed)) ? 1 : 0;
}

#if PSCORDIA_ENABLE_VIDEO
bool decodeWithFfmpegFallback(const std::vector<uint8_t>& raw,
                              int maxW,
                              int maxH,
                              int& outW,
                              int& outH,
                              std::vector<uint8_t>& outRgba) {
    if (raw.size() < 12) {
        return false;
    }
    AVCodecID codecId = AV_CODEC_ID_NONE;
    if (raw[0] == 0xFF && raw[1] == 0xD8 && raw[2] == 0xFF) {
        codecId = AV_CODEC_ID_MJPEG;
    } else if (std::memcmp(raw.data(), "RIFF", 4) == 0 &&
               std::memcmp(raw.data() + 8, "WEBP", 4) == 0) {
        codecId = AV_CODEC_ID_WEBP;
    } else if (std::memcmp(raw.data(), "GIF87a", 6) == 0 ||
               std::memcmp(raw.data(), "GIF89a", 6) == 0) {
        codecId = AV_CODEC_ID_GIF;
    } else {
        return false;
    }

    // Pre-validate container dimensions before invoking FFmpeg decoder (IMG-1).
    int probeW = 0;
    int probeH = 0;
    if (probeImageDimensions(raw, probeW, probeH)) {
        if (probeW <= 0 || probeH <= 0 ||
            probeW > kChatImageMaxDim || probeH > kChatImageMaxDim ||
            (static_cast<uint64_t>(probeW) * static_cast<uint64_t>(probeH)) >
                static_cast<uint64_t>(kChatImageMaxPixels)) {
            return false;
        }
    }

    const AVCodec* codec = avcodec_find_decoder(codecId);
    if (!codec) {
        return false;
    }
    auto ctxDeleter = [](AVCodecContext* p) { if (p) avcodec_free_context(&p); };
    auto pktDeleter = [](AVPacket* p) { if (p) av_packet_free(&p); };
    auto frameDeleter = [](AVFrame* p) { if (p) av_frame_free(&p); };
    auto swsDeleter = [](SwsContext* p) { if (p) sws_freeContext(p); };

    std::unique_ptr<AVCodecContext, decltype(ctxDeleter)> ctx(avcodec_alloc_context3(codec), ctxDeleter);
    std::unique_ptr<AVPacket, decltype(pktDeleter)> pkt(av_packet_alloc(), pktDeleter);
    std::unique_ptr<AVFrame, decltype(frameDeleter)> frame(av_frame_alloc(), frameDeleter);
    std::unique_ptr<SwsContext, decltype(swsDeleter)> sws(nullptr, swsDeleter);
    bool ok = false;

    if (ctx && pkt && frame) {
        // Bound decoder pixel allocation and thread count BEFORE avcodec_open2 (IMG-1).
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(57, 64, 100)
        ctx->max_pixels = static_cast<int64_t>(kChatImageMaxPixels);
#endif
        ctx->thread_count = 1;
        if (avcodec_open2(ctx.get(), codec, nullptr) >= 0 &&
            av_new_packet(pkt.get(), static_cast<int>(raw.size())) >= 0) {
            std::memcpy(pkt->data, raw.data(), raw.size());
            if (avcodec_send_packet(ctx.get(), pkt.get()) >= 0 && avcodec_receive_frame(ctx.get(), frame.get()) >= 0) {
                const int srcW = frame->width;
                const int srcH = frame->height;
                if (srcW > 0 && srcH > 0 &&
                    srcW <= kChatImageMaxDim && srcH <= kChatImageMaxDim &&
                    (static_cast<uint64_t>(srcW) * static_cast<uint64_t>(srcH)) <=
                        static_cast<uint64_t>(kChatImageMaxPixels)) {
                    int dstW = srcW;
                    int dstH = srcH;
                    computeFittedImageSize(srcW, srcH, maxW, maxH, dstW, dstH);
                    sws.reset(sws_getContext(
                        srcW, srcH, static_cast<AVPixelFormat>(frame->format),
                        dstW, dstH, AV_PIX_FMT_RGBA,
                        SWS_BILINEAR, nullptr, nullptr, nullptr));
                    if (sws) {
                        const size_t stride = static_cast<size_t>(dstW) * 4u;
                        outRgba.resize(stride * static_cast<size_t>(dstH));
                        uint8_t* dstSlice[4] = { outRgba.data(), nullptr, nullptr, nullptr };
                        int dstStride[4] = { static_cast<int>(stride), 0, 0, 0 };
                        const int scaledRows =
                            sws_scale(sws.get(), frame->data, frame->linesize, 0, srcH, dstSlice, dstStride);
                        if (scaledRows == dstH) {
                            outW = dstW;
                            outH = dstH;
                            applyRoundedCornersAlpha(outRgba, outW, outH, std::min(8, std::min(outW, outH) / 4));
                            ok = true;
                        }
                    }
                }
            }
        }
    }

    if (!ok) outRgba.clear();
    return ok;
}
#endif

}  // namespace

bool ChatImageCache::decodeImageBytes(const std::vector<uint8_t>& body,
                                      int maxW,
                                      int maxH,
                                      int& outW,
                                      int& outH,
                                      std::vector<uint8_t>& outRgba) {
    if (decodePngChatImage(body, maxW, maxH, outW, outH, outRgba)) {
        return true;
    }
#if PSCORDIA_ENABLE_VIDEO
    return decodeWithFfmpegFallback(body, maxW, maxH, outW, outH, outRgba);
#else
    return false;
#endif
}

ChatImageCache::~ChatImageCache() {
    shutdown();
}

void ChatImageCache::start(bool verifyTls) {
    if (running_.exchange(true)) {
        return;
    }
    verifyTls_ = verifyTls;
    if (!worker_.start([this]() { workerLoop(); }, 256u * 1024u)) {
        running_.store(false);
    }
}

void ChatImageCache::shutdown() {
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard<std::mutex> lk(reqMutex_);
        pendingJobs_.clear();
        inFlightKeys_.clear();
        failedEntries_.clear();
        failedOrder_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(readyMutex_);
        readyQueue_.clear();
        readyBytes_ = 0;
    }
    for (auto& kv : textures_) {
        if (kv.second.texture) {
            SDL_DestroyTexture(kv.second.texture);
        }
    }
    textures_.clear();
    lruOrder_.clear();
    totalTextureBytes_ = 0;
}

void ChatImageCache::request(const MessageAttachment& att) {
    if (!att.isImage || !running_.load(std::memory_order_relaxed)) {
        return;
    }
    const std::string key = chatImageCacheKey(att);
    if (key.empty() || textures_.find(key) != textures_.end()) {
        return;
    }
    const std::string safeUrl = buildSafeDiscordImageUrl(att, kMaxDisplayW, kMaxDisplayH);
    if (safeUrl.empty()) {
        markFailed(key, "");
        return;
    }

    const int64_t nowMs = nowMonotonicMs();
    std::lock_guard<std::mutex> lk(reqMutex_);
    auto fit = failedEntries_.find(key);
    if (fit != failedEntries_.end()) {
        const bool expired = (nowMs - fit->second.failedAtMs) >= kFailureTtlMs;
        const bool urlChanged = !fit->second.url.empty() && fit->second.url != safeUrl;
        if (expired || urlChanged) {
            failedEntries_.erase(fit);
            auto oit = std::find(failedOrder_.begin(), failedOrder_.end(), key);
            if (oit != failedOrder_.end()) {
                failedOrder_.erase(oit);
            }
        } else {
            return;
        }
    }
    if (inFlightKeys_.count(key) > 0) {
        return;
    }
    // Only record in-flight tracking when the job is actually admitted into pendingJobs_ (IMG-2/IMG-5).
    if (pendingJobs_.size() >= kMaxPendingJobs) {
        return;
    }
    auto ins = inFlightKeys_.insert(key);
    try {
        pendingJobs_.push_back(PendingJob{key, safeUrl});
    } catch (...) {
        if (ins.second) {
            inFlightKeys_.erase(key);
        }
        throw;
    }
}

ChatImageCache::TextureView ChatImageCache::get(const std::string& key) const {
    auto it = textures_.find(key);
    if (it == textures_.end() || !it->second.texture) {
        return {};
    }
    // True LRU: touch recency on every hit so visible textures are not evicted (IMG-2).
    lruOrder_.splice(lruOrder_.end(), lruOrder_, it->second.lruIt);
    return TextureView{it->second.texture, it->second.width, it->second.height};
}

bool ChatImageCache::hasFailed(const std::string& key) const {
    const int64_t nowMs = nowMonotonicMs();
    std::lock_guard<std::mutex> lk(reqMutex_);
    auto it = failedEntries_.find(key);
    if (it == failedEntries_.end()) {
        return false;
    }
    return (nowMs - it->second.failedAtMs) < kFailureTtlMs;
}

void ChatImageCache::markFailed(const std::string& key, const std::string& url) {
    const int64_t nowMs = nowMonotonicMs();
    std::lock_guard<std::mutex> lk(reqMutex_);
    inFlightKeys_.erase(key);
    auto it = failedEntries_.find(key);
    if (it != failedEntries_.end()) {
        it->second = FailedEntry{url, nowMs};
        auto oit = std::find(failedOrder_.begin(), failedOrder_.end(), key);
        if (oit != failedOrder_.end()) {
            failedOrder_.erase(oit);
        }
        failedOrder_.push_back(key);
        return;
    }
    while (failedOrder_.size() >= kMaxTrackedKeys) {
        failedEntries_.erase(failedOrder_.front());
        failedOrder_.pop_front();
    }
    failedEntries_[key] = FailedEntry{url, nowMs};
    failedOrder_.push_back(key);
}

void ChatImageCache::clearInFlight(const std::string& key) {
    std::lock_guard<std::mutex> lk(reqMutex_);
    inFlightKeys_.erase(key);
}

void ChatImageCache::evictBeforeAlloc(size_t neededBytes, const std::string& replaceKey) {
    // Release replaced texture first so totalTextureBytes_ accurately accounts for it (IMG-4).
    auto existingIt = textures_.find(replaceKey);
    if (existingIt != textures_.end()) {
        if (existingIt->second.texture) {
            SDL_DestroyTexture(existingIt->second.texture);
        }
        totalTextureBytes_ = (totalTextureBytes_ >= existingIt->second.bytes)
            ? (totalTextureBytes_ - existingIt->second.bytes) : 0;
        lruOrder_.erase(existingIt->second.lruIt);
        textures_.erase(existingIt);
    }
    while (!lruOrder_.empty() &&
           (textures_.size() >= kMaxCachedTextures ||
            totalTextureBytes_ + neededBytes > kMaxCachedTextureBytes)) {
        const std::string victim = lruOrder_.front();
        lruOrder_.pop_front();
        auto vit = textures_.find(victim);
        if (vit != textures_.end()) {
            if (vit->second.texture) {
                SDL_DestroyTexture(vit->second.texture);
            }
            totalTextureBytes_ = (totalTextureBytes_ >= vit->second.bytes)
                ? (totalTextureBytes_ - vit->second.bytes) : 0;
            textures_.erase(vit);
        }
    }
}

void ChatImageCache::pumpUploads(SDL_Renderer* renderer) {
    if (!renderer) {
        return;
    }
    // Process one ready image at a time to keep peak in-flight memory bounded (IMG-4).
    while (true) {
        ReadyImage item;
        {
            std::lock_guard<std::mutex> lk(readyMutex_);
            if (readyQueue_.empty()) {
                break;
            }
            item = std::move(readyQueue_.front());
            readyQueue_.pop_front();
            readyBytes_ = (readyBytes_ >= item.rgba.size()) ? (readyBytes_ - item.rgba.size()) : 0;
        }

        if (item.width <= 0 || item.height <= 0 || item.rgba.empty()) {
            clearInFlight(item.key);
            continue;
        }
        const size_t pxCount = static_cast<size_t>(item.width) * static_cast<size_t>(item.height);
        const size_t texBytes = pxCount * 4u;
        if (item.rgba.size() < texBytes || texBytes > kMaxCachedTextureBytes) {
            clearInFlight(item.key);
            continue;
        }

        // Evict LRU entries BEFORE allocating the new SDL surface/texture (IMG-4).
        evictBeforeAlloc(texBytes, item.key);

        // ARGB8888 matches SDL_ttf and avoids white-square uploads on PS4 ScePigletv2VSH.
        SDL_Surface* surf = SDL_CreateRGBSurface(
            0, item.width, item.height, 32,
            0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u);
        if (!surf) {
            markFailed(item.key, item.url);
            continue;
        }
        auto* dstPixels = static_cast<uint32_t*>(surf->pixels);
        const uint8_t* src = item.rgba.data();
        for (size_t i = 0; i < pxCount; ++i) {
            const uint32_t r = src[i * 4 + 0];
            const uint32_t g = src[i * 4 + 1];
            const uint32_t b = src[i * 4 + 2];
            const uint32_t a = src[i * 4 + 3];
            dstPixels[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
        SDL_Texture* tex = SDL_CreateTextureFromSurface(renderer, surf);
        SDL_FreeSurface(surf);
        if (!tex) {
            markFailed(item.key, item.url);
            continue;
        }
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);

        lruOrder_.push_back(item.key);
        auto lruIt = std::prev(lruOrder_.end());
        textures_[item.key] = TextureEntry{tex, item.width, item.height, texBytes, lruIt};
        totalTextureBytes_ += texBytes;
        clearInFlight(item.key);
    }
}

void ChatImageCache::workerLoop() {
    struct RunningGuard {
        std::atomic<bool>& flag;
        ~RunningGuard() { flag.store(false, std::memory_order_release); }
    } runningGuard{running_};

    const std::string caPath = resolveCaBundlePath();
    bool loggedMissingCa = false;

    while (running_.load(std::memory_order_relaxed)) {
        PendingJob job;
        bool hasJob = false;
        {
            std::lock_guard<std::mutex> lk(reqMutex_);
            if (!pendingJobs_.empty()) {
                job = std::move(pendingJobs_.front());
                pendingJobs_.pop_front();
                hasJob = true;
            }
        }

        if (!hasJob) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            continue;
        }

        try {
            CURL* curl = curl_easy_init();
            if (!curl) {
                markFailed(job.key, job.url);
                continue;
            }

            std::string tlsErr;
            if (!configureCurlTls(curl, verifyTls_, caPath, tlsErr, true)) {
                if (!loggedMissingCa) {
                    loggedMissingCa = true;
                    PSC_LOG_ERROR("IMG", tlsErr);
                }
                curl_easy_cleanup(curl);
                markFailed(job.key, job.url);
                continue;
            }

            std::vector<uint8_t> body;
            curl_easy_setopt(curl, CURLOPT_URL, job.url.c_str());
            curl_easy_setopt(curl, CURLOPT_USERAGENT, "PSCordia/0.1");
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curlWriteBounded);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &curlProgressAbortCb);
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &running_);

            const CURLcode res = curl_easy_perform(curl);
            long httpCode = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
            curl_easy_cleanup(curl);

            if (!running_.load(std::memory_order_relaxed)) {
                clearInFlight(job.key);
                break;
            }
            if (res != CURLE_OK || httpCode != 200 || body.empty()) {
                markFailed(job.key, job.url);
                continue;
            }

            ReadyImage ready;
            ready.key = job.key;
            ready.url = job.url;
            if (!decodeImageBytes(body, kMaxDisplayW, kMaxDisplayH, ready.width, ready.height, ready.rgba) ||
                ready.rgba.empty()) {
                markFailed(job.key, job.url);
                continue;
            }

            bool enqueued = false;
            {
                std::lock_guard<std::mutex> lk(readyMutex_);
                if (readyQueue_.size() < kMaxReadyItems &&
                    readyBytes_ + ready.rgba.size() <= kMaxReadyBytes) {
                    const size_t addedBytes = ready.rgba.size();
                    readyQueue_.push_back(std::move(ready));
                    readyBytes_ += addedBytes;
                    enqueued = true;
                }
            }
            if (!enqueued) {
                // Release in-flight mark so a later scroll/request can retry when queue drains (IMG-2).
                clearInFlight(job.key);
            }
        } catch (...) {
            markFailed(job.key, job.url);
        }
    }
}

}  // namespace pscordia
