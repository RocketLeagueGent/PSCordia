#include "pscordia/ui/chat_image_cache.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/ui/chat_image_util.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <curl/curl.h>
#include <sys/stat.h>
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

bool isRegularFile(const std::string& path) {
    struct stat st {};
    return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

size_t curlWriteBounded(char* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t total = size * nmemb;
    auto* vec = static_cast<std::vector<uint8_t>*>(userdata);
    if (!vec || total > ChatImageCache::kMaxDownloadBytes ||
        vec->size() > ChatImageCache::kMaxDownloadBytes - total) {
        return 0;
    }
    vec->insert(vec->end(), reinterpret_cast<uint8_t*>(ptr), reinterpret_cast<uint8_t*>(ptr) + total);
    return total;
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

    const AVCodec* codec = avcodec_find_decoder(codecId);
    if (!codec) {
        return false;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* sws = nullptr;
    bool ok = false;

    if (ctx && pkt && frame && avcodec_open2(ctx, codec, nullptr) >= 0) {
        if (av_new_packet(pkt, static_cast<int>(raw.size())) >= 0) {
            std::memcpy(pkt->data, raw.data(), raw.size());
            if (avcodec_send_packet(ctx, pkt) >= 0 && avcodec_receive_frame(ctx, frame) >= 0) {
                const int srcW = frame->width;
                const int srcH = frame->height;
                if (srcW > 0 && srcH > 0 &&
                    srcW <= kChatImageMaxDim && srcH <= kChatImageMaxDim &&
                    (static_cast<uint64_t>(srcW) * static_cast<uint64_t>(srcH)) <=
                        static_cast<uint64_t>(kChatImageMaxPixels)) {
                    int dstW = srcW;
                    int dstH = srcH;
                    computeFittedImageSize(srcW, srcH, maxW, maxH, dstW, dstH);
                    sws = sws_getContext(
                        srcW, srcH, static_cast<AVPixelFormat>(frame->format),
                        dstW, dstH, AV_PIX_FMT_RGBA,
                        SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (sws) {
                        const size_t stride = static_cast<size_t>(dstW) * 4u;
                        outRgba.resize(stride * static_cast<size_t>(dstH));
                        uint8_t* dstSlice[4] = { outRgba.data(), nullptr, nullptr, nullptr };
                        int dstStride[4] = { static_cast<int>(stride), 0, 0, 0 };
                        sws_scale(sws, frame->data, frame->linesize, 0, srcH, dstSlice, dstStride);
                        outW = dstW;
                        outH = dstH;
                        applyRoundedCornersAlpha(outRgba, outW, outH, std::min(8, std::min(outW, outH) / 4));
                        ok = true;
                    }
                }
            }
        }
    }

    if (sws) sws_freeContext(sws);
    if (frame) av_frame_free(&frame);
    if (pkt) av_packet_free(&pkt);
    if (ctx) avcodec_free_context(&ctx);
    if (!ok) outRgba.clear();
    return ok;
}
#endif

}  // namespace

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
    running_.store(false);
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard<std::mutex> lk(reqMutex_);
        pendingJobs_.clear();
        requestedKeys_.clear();
        requestedOrder_.clear();
        failedKeys_.clear();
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
        markFailed(key);
        return;
    }

    std::lock_guard<std::mutex> lk(reqMutex_);
    if (failedKeys_.count(key) > 0 || requestedKeys_.count(key) > 0) {
        return;
    }
    while (requestedOrder_.size() >= kMaxTrackedKeys) {
        requestedKeys_.erase(requestedOrder_.front());
        requestedOrder_.pop_front();
    }
    requestedKeys_.insert(key);
    requestedOrder_.push_back(key);
    if (pendingJobs_.size() < kMaxPendingJobs) {
        pendingJobs_.push_back(PendingJob{key, safeUrl});
    }
}

ChatImageCache::TextureView ChatImageCache::get(const std::string& key) const {
    auto it = textures_.find(key);
    if (it == textures_.end() || !it->second.texture) {
        return {};
    }
    return TextureView{it->second.texture, it->second.width, it->second.height};
}

bool ChatImageCache::hasFailed(const std::string& key) const {
    std::lock_guard<std::mutex> lk(reqMutex_);
    return failedKeys_.count(key) > 0;
}

void ChatImageCache::markFailed(const std::string& key) {
    std::lock_guard<std::mutex> lk(reqMutex_);
    if (failedKeys_.count(key) > 0) {
        return;
    }
    while (failedOrder_.size() >= kMaxTrackedKeys) {
        failedKeys_.erase(failedOrder_.front());
        failedOrder_.pop_front();
    }
    failedKeys_.insert(key);
    failedOrder_.push_back(key);
}

void ChatImageCache::pumpUploads(SDL_Renderer* renderer) {
    if (!renderer) {
        return;
    }
    std::deque<ReadyImage> batch;
    {
        std::lock_guard<std::mutex> lk(readyMutex_);
        batch.swap(readyQueue_);
        readyBytes_ = 0;
    }

    for (const auto& item : batch) {
        if (item.width <= 0 || item.height <= 0 || item.rgba.empty()) {
            continue;
        }
        const size_t pxCount = static_cast<size_t>(item.width) * static_cast<size_t>(item.height);
        const size_t texBytes = pxCount * 4u;
        if (item.rgba.size() < texBytes) {
            continue;
        }
        // ARGB8888 matches SDL_ttf and avoids white-square uploads on PS4 ScePigletv2VSH.
        SDL_Surface* surf = SDL_CreateRGBSurface(
            0, item.width, item.height, 32,
            0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u);
        if (!surf) {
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
            continue;
        }
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);

        auto existingIt = textures_.find(item.key);
        if (existingIt != textures_.end()) {
            if (existingIt->second.texture) {
                SDL_DestroyTexture(existingIt->second.texture);
            }
            if (totalTextureBytes_ >= existingIt->second.bytes) {
                totalTextureBytes_ -= existingIt->second.bytes;
            } else {
                totalTextureBytes_ = 0;
            }
            existingIt->second = TextureEntry{tex, item.width, item.height, texBytes};
            totalTextureBytes_ += texBytes;
            auto lit = std::find(lruOrder_.begin(), lruOrder_.end(), item.key);
            if (lit != lruOrder_.end()) {
                lruOrder_.erase(lit);
            }
            lruOrder_.push_back(item.key);
        } else {
            while (!lruOrder_.empty() &&
                   (textures_.size() >= kMaxCachedTextures ||
                    totalTextureBytes_ + texBytes > kMaxCachedTextureBytes)) {
                const std::string victim = lruOrder_.front();
                lruOrder_.pop_front();
                auto vit = textures_.find(victim);
                if (vit != textures_.end()) {
                    if (vit->second.texture) {
                        SDL_DestroyTexture(vit->second.texture);
                    }
                    if (totalTextureBytes_ >= vit->second.bytes) {
                        totalTextureBytes_ -= vit->second.bytes;
                    } else {
                        totalTextureBytes_ = 0;
                    }
                    textures_.erase(vit);
                }
            }
            textures_[item.key] = TextureEntry{tex, item.width, item.height, texBytes};
            lruOrder_.push_back(item.key);
            totalTextureBytes_ += texBytes;
        }
    }
}

void ChatImageCache::workerLoop() {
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

        if (verifyTls_ && !isRegularFile(caPath)) {
            if (!loggedMissingCa) {
                loggedMissingCa = true;
                PSC_LOG_ERROR("IMG", "TLS verification required but CA bundle missing: " + caPath);
            }
            markFailed(job.key);
            continue;
        }

        CURL* curl = curl_easy_init();
        if (!curl) {
            markFailed(job.key);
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
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
#else
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
#endif
        if (verifyTls_) {
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
            curl_easy_setopt(curl, CURLOPT_CAINFO, caPath.c_str());
        } else {
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
        }

        const CURLcode res = curl_easy_perform(curl);
        long httpCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_easy_cleanup(curl);

        if (res != CURLE_OK || httpCode != 200 || body.empty()) {
            markFailed(job.key);
            continue;
        }

        ReadyImage ready;
        ready.key = job.key;
        bool decoded = decodePngChatImage(body, kMaxDisplayW, kMaxDisplayH, ready.width, ready.height, ready.rgba);
#if PSCORDIA_ENABLE_VIDEO
        if (!decoded) {
            decoded = decodeWithFfmpegFallback(body, kMaxDisplayW, kMaxDisplayH, ready.width, ready.height, ready.rgba);
        }
#endif
        if (!decoded || ready.rgba.empty()) {
            markFailed(job.key);
            continue;
        }

        std::lock_guard<std::mutex> lk(readyMutex_);
        if (readyQueue_.size() < kMaxReadyItems &&
            readyBytes_ + ready.rgba.size() <= kMaxReadyBytes) {
            readyBytes_ += ready.rgba.size();
            readyQueue_.push_back(std::move(ready));
        }
    }
}

}  // namespace pscordia
