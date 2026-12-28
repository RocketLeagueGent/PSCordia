#include "pscordia/ui/chat_image_util.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <png.h>

namespace pscordia {

namespace {

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string stripQueryAndFragment(const std::string& url) {
    const size_t q = url.find_first_of("?#");
    return (q == std::string::npos) ? url : url.substr(0, q);
}

bool isNumericSnowflake(const std::string& s) {
    if (s.empty() || s.size() > 24u) return false;
    for (unsigned char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

bool hasExactQueryParam(const std::string& query, const std::string& nameLower) {
    size_t pos = 0;
    while (pos < query.size()) {
        const size_t amp = query.find('&', pos);
        const std::string pair = (amp == std::string::npos)
            ? query.substr(pos)
            : query.substr(pos, amp - pos);
        const size_t eq = pair.find('=');
        const std::string k = toLowerAscii((eq == std::string::npos) ? pair : pair.substr(0, eq));
        if (k == nameLower) {
            return true;
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return false;
}

bool isProxyHost(const std::string& hostLower) {
    return hostLower == "media.discordapp.net" ||
           hostLower == "images-ext-1.discordapp.net" ||
           hostLower == "images-ext-2.discordapp.net" ||
           hostLower == "media.discord.com";
}

bool isAllowedHost(const std::string& hostLower) {
    return hostLower == "cdn.discordapp.com" ||
           hostLower == "cdn.discord.com" ||
           isProxyHost(hostLower);
}

struct PngMemReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t offset = 0;
};

void pngReadMemCallback(png_structp pngPtr, png_bytep outBytes, png_size_t bytesToRead) {
    auto* r = static_cast<PngMemReader*>(png_get_io_ptr(pngPtr));
    if (!r || bytesToRead > r->size || r->offset > r->size - bytesToRead) {
        png_error(pngPtr, "PNG EOF");
        return;
    }
    std::memcpy(outBytes, r->data + r->offset, bytesToRead);
    r->offset += bytesToRead;
}

bool decodePngRawRgba(const std::vector<uint8_t>& raw,
                      int& outW,
                      int& outH,
                      uint8_t*& outBuf,
                      size_t& outSize) {
    outW = 0;
    outH = 0;
    outBuf = nullptr;
    outSize = 0;

    if (raw.size() < 8 || png_sig_cmp(const_cast<png_bytep>(raw.data()), 0, 8) != 0) {
        return false;
    }

    png_structp pngPtr = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!pngPtr) {
        return false;
    }
    png_infop infoPtr = png_create_info_struct(pngPtr);
    if (!infoPtr) {
        png_destroy_read_struct(&pngPtr, nullptr, nullptr);
        return false;
    }

    uint8_t* volatile volBuf = nullptr;
    png_bytep* volatile volRows = nullptr;

    if (setjmp(png_jmpbuf(pngPtr))) {
        std::free(volRows);
        std::free(volBuf);
        png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);
        return false;
    }

    // Limit libpng metadata/chunk allocations BEFORE reading IHDR/chunks (IMG-4).
    png_set_user_limits(pngPtr,
                        static_cast<png_uint_32>(kChatImageMaxDim),
                        static_cast<png_uint_32>(kChatImageMaxDim));
#ifdef PNG_SET_CHUNK_CACHE_MAX_SUPPORTED
    png_set_chunk_cache_max(pngPtr, 32u);
#endif
#ifdef PNG_SET_CHUNK_MALLOC_MAX_SUPPORTED
    png_set_chunk_malloc_max(pngPtr, 2u * 1024u * 1024u);
#endif

    PngMemReader mem{raw.data(), raw.size(), 0};
    png_set_read_fn(pngPtr, &mem, pngReadMemCallback);
    png_read_info(pngPtr, infoPtr);

    const png_uint_32 width = png_get_image_width(pngPtr, infoPtr);
    const png_uint_32 height = png_get_image_height(pngPtr, infoPtr);
    const png_byte colorType = png_get_color_type(pngPtr, infoPtr);
    const png_byte bitDepth = png_get_bit_depth(pngPtr, infoPtr);

    if (width == 0 || height == 0 ||
        width > static_cast<png_uint_32>(kChatImageMaxDim) ||
        height > static_cast<png_uint_32>(kChatImageMaxDim) ||
        (static_cast<uint64_t>(width) * static_cast<uint64_t>(height)) >
            static_cast<uint64_t>(kChatImageMaxPixels)) {
        png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);
        return false;
    }

    if (bitDepth == 16) {
        png_set_strip_16(pngPtr);
    }
    if (colorType == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(pngPtr);
    }
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) {
        png_set_expand_gray_1_2_4_to_8(pngPtr);
    }
    if (png_get_valid(pngPtr, infoPtr, PNG_INFO_tRNS)) {
        png_set_tRNS_to_alpha(pngPtr);
    }
    if (colorType == PNG_COLOR_TYPE_RGB ||
        colorType == PNG_COLOR_TYPE_GRAY ||
        colorType == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(pngPtr, 0xFF, PNG_FILLER_AFTER);
    }
    if (colorType == PNG_COLOR_TYPE_GRAY ||
        colorType == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(pngPtr);
    }

    png_read_update_info(pngPtr, infoPtr);

    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    const size_t totalBytes = rowBytes * static_cast<size_t>(height);
    if (totalBytes == 0) {
        png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);
        return false;
    }

    volBuf = static_cast<uint8_t*>(std::malloc(totalBytes));
    volRows = static_cast<png_bytep*>(std::malloc(static_cast<size_t>(height) * sizeof(png_bytep)));
    if (!volBuf || !volRows) {
        std::free(volRows);
        std::free(volBuf);
        png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);
        return false;
    }
    for (png_uint_32 y = 0; y < height; ++y) {
        volRows[y] = volBuf + static_cast<size_t>(y) * rowBytes;
    }

    png_read_image(pngPtr, volRows);
    // Require complete IEND chunk before accepting decoded PNG (IMG-7).
    png_read_end(pngPtr, nullptr);

    std::free(volRows);
    volRows = nullptr;
    png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);

    outW = static_cast<int>(width);
    outH = static_cast<int>(height);
    outBuf = volBuf;
    outSize = totalBytes;
    return true;
}

uint16_t readLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint16_t readBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t readLe24(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16);
}

}  // namespace

std::string chatImageCacheKey(const MessageAttachment& att) {
    // Numeric attachment snowflakes uniquely identify the resource across signature refreshes.
    // Embeds/synthetic IDs include an FNV-1a hash of the query-stripped URL so edits bust cache (IMG-8).
    if (isNumericSnowflake(att.id)) {
        return att.id;
    }
    const std::string chosen = !att.proxyUrl.empty() ? att.proxyUrl : att.url;
    const std::string base = stripQueryAndFragment(chosen);
    char hexBuf[17] {};
    std::snprintf(hexBuf, sizeof(hexBuf), "%016llx", static_cast<unsigned long long>(fnv1a64(base)));
    std::string key = att.id.empty() ? std::string("url:") : (att.id + ":");
    key += hexBuf;
    if (key.size() > 192u) {
        key.resize(192u);
    }
    return key;
}

bool isAllowedDiscordImageUrl(const std::string& url, std::string* outHost) {
    if (url.size() <= 8u || url.size() > kMaxAttachmentUrlLen) {
        return false;
    }
    for (unsigned char ch : url) {
        if (ch <= 0x20u || ch >= 0x7Fu) {
            return false;
        }
    }
    if (url.rfind("https://", 0) != 0) {
        return false;
    }
    const size_t authStart = 8u;
    const size_t authEnd = url.find_first_of("/?#", authStart);
    const std::string authority =
        (authEnd == std::string::npos) ? url.substr(authStart) : url.substr(authStart, authEnd - authStart);
    if (authority.empty()) {
        return false;
    }
    if (authority.find('@') != std::string::npos ||
        authority.find(':') != std::string::npos ||
        authority.find('[') != std::string::npos ||
        authority.find(']') != std::string::npos) {
        return false;
    }
    const std::string hostLower = toLowerAscii(authority);
    if (!isAllowedHost(hostLower)) {
        return false;
    }
    if (outHost) {
        *outHost = hostLower;
    }
    return true;
}

void computeFittedImageSize(int srcW, int srcH, int maxW, int maxH, int& outW, int& outH) {
    if (maxW <= 0) maxW = 1;
    if (maxH <= 0) maxH = 1;
    if (srcW <= 0 || srcH <= 0) {
        outW = maxW;
        outH = maxH;
        return;
    }
    if (srcW <= maxW && srcH <= maxH) {
        outW = srcW;
        outH = srcH;
        return;
    }
    const double scaleW = static_cast<double>(maxW) / static_cast<double>(srcW);
    const double scaleH = static_cast<double>(maxH) / static_cast<double>(srcH);
    const double scale = std::min(scaleW, scaleH);
    outW = std::max(1, std::min(maxW, static_cast<int>(std::llround(static_cast<double>(srcW) * scale))));
    outH = std::max(1, std::min(maxH, static_cast<int>(std::llround(static_cast<double>(srcH) * scale))));
}

std::string buildSafeDiscordImageUrl(const MessageAttachment& att, int maxW, int maxH) {
    std::string hostLower;
    std::string baseUrl;
    if (isAllowedDiscordImageUrl(att.proxyUrl, &hostLower)) {
        baseUrl = att.proxyUrl;
    } else if (isAllowedDiscordImageUrl(att.url, &hostLower)) {
        baseUrl = att.url;
    } else {
        return {};
    }

    if (isProxyHost(hostLower)) {
        // Split fragment before inspecting exact query param names (IMG-8).
        const size_t hashPos = baseUrl.find('#');
        std::string beforeFrag = (hashPos == std::string::npos) ? baseUrl : baseUrl.substr(0, hashPos);
        const std::string fragment = (hashPos == std::string::npos) ? "" : baseUrl.substr(hashPos);
        const size_t qPos = beforeFrag.find('?');
        const std::string query = (qPos == std::string::npos) ? "" : beforeFrag.substr(qPos + 1);
        std::string suffix;
        const bool hasFmt = hasExactQueryParam(query, "format");
        const bool hasW = hasExactQueryParam(query, "width");
        const bool hasH = hasExactQueryParam(query, "height");
        if (!hasFmt || !hasW || !hasH) {
            int tw = maxW;
            int th = maxH;
            if (att.width > 0 && att.height > 0) {
                computeFittedImageSize(att.width, att.height, maxW, maxH, tw, th);
            }
            bool needSep = (qPos == std::string::npos);
            auto addParam = [&](const std::string& kv) {
                suffix.push_back(needSep ? '?' : '&');
                needSep = false;
                suffix += kv;
            };
            if (!hasFmt) addParam("format=png");
            if (!hasW) addParam("width=" + std::to_string(std::max(1, tw)));
            if (!hasH) addParam("height=" + std::to_string(std::max(1, th)));
            if (beforeFrag.size() + suffix.size() + fragment.size() <= kMaxAttachmentUrlLen + 64u) {
                beforeFrag += suffix;
            }
        }
        return beforeFrag + fragment;
    }
    return baseUrl;
}

bool probeImageDimensions(const std::vector<uint8_t>& raw, int& outW, int& outH) {
    outW = 0;
    outH = 0;
    if (raw.size() >= 10 &&
        (std::memcmp(raw.data(), "GIF87a", 6) == 0 || std::memcmp(raw.data(), "GIF89a", 6) == 0)) {
        outW = static_cast<int>(readLe16(raw.data() + 6));
        outH = static_cast<int>(readLe16(raw.data() + 8));
        return outW > 0 && outH > 0;
    }
    if (raw.size() >= 30 &&
        std::memcmp(raw.data(), "RIFF", 4) == 0 &&
        std::memcmp(raw.data() + 8, "WEBP", 4) == 0) {
        if (std::memcmp(raw.data() + 12, "VP8X", 4) == 0) {
            outW = static_cast<int>(readLe24(raw.data() + 24) + 1u);
            outH = static_cast<int>(readLe24(raw.data() + 27) + 1u);
            return outW > 0 && outH > 0;
        }
        if (std::memcmp(raw.data() + 12, "VP8 ", 4) == 0 &&
            raw[23] == 0x9D && raw[24] == 0x01 && raw[25] == 0x2A) {
            outW = static_cast<int>(readLe16(raw.data() + 26) & 0x3FFFu);
            outH = static_cast<int>(readLe16(raw.data() + 28) & 0x3FFFu);
            return outW > 0 && outH > 0;
        }
        if (std::memcmp(raw.data() + 12, "VP8L", 4) == 0 && raw[20] == 0x2F) {
            const uint32_t bits = static_cast<uint32_t>(raw[21]) |
                                  (static_cast<uint32_t>(raw[22]) << 8) |
                                  (static_cast<uint32_t>(raw[23]) << 16) |
                                  (static_cast<uint32_t>(raw[24]) << 24);
            outW = static_cast<int>((bits & 0x3FFFu) + 1u);
            outH = static_cast<int>(((bits >> 14) & 0x3FFFu) + 1u);
            return outW > 0 && outH > 0;
        }
        return false;
    }
    if (raw.size() >= 4 && raw[0] == 0xFF && raw[1] == 0xD8 && raw[2] == 0xFF) {
        size_t pos = 2;
        while (pos + 4 <= raw.size()) {
            if (raw[pos] != 0xFF) {
                ++pos;
                continue;
            }
            while (pos < raw.size() && raw[pos] == 0xFF) {
                ++pos;
            }
            if (pos >= raw.size()) break;
            const uint8_t marker = raw[pos++];
            if (marker == 0xD9 || marker == 0xDA) break; // EOI or SOS
            if (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD8) || marker == 0x01) continue;
            if (pos + 2 > raw.size()) break;
            const uint16_t segLen = readBe16(raw.data() + pos);
            if (segLen < 2 || pos + segLen > raw.size()) break;
            if ((marker >= 0xC0 && marker <= 0xC3) ||
                (marker >= 0xC5 && marker <= 0xC7) ||
                (marker >= 0xC9 && marker <= 0xCB) ||
                (marker >= 0xCD && marker <= 0xCF)) {
                if (segLen >= 7) {
                    outH = static_cast<int>(readBe16(raw.data() + pos + 3));
                    outW = static_cast<int>(readBe16(raw.data() + pos + 5));
                    return outW > 0 && outH > 0;
                }
                break;
            }
            pos += segLen;
        }
        return false;
    }
    return false;
}

bool downsampleRgbaBox(const uint8_t* src,
                       int srcW,
                       int srcH,
                       int dstW,
                       int dstH,
                       std::vector<uint8_t>& outRgba) {
    if (!src || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
        return false;
    }
    const size_t dstBytes = static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4u;
    outRgba.assign(dstBytes, 0);

    for (int dy = 0; dy < dstH; ++dy) {
        const int y0 = static_cast<int>((static_cast<int64_t>(dy) * srcH) / dstH);
        int y1 = static_cast<int>((static_cast<int64_t>(dy + 1) * srcH) / dstH);
        if (y1 <= y0) y1 = std::min(srcH, y0 + 1);
        for (int dx = 0; dx < dstW; ++dx) {
            const int x0 = static_cast<int>((static_cast<int64_t>(dx) * srcW) / dstW);
            int x1 = static_cast<int>((static_cast<int64_t>(dx + 1) * srcW) / dstW);
            if (x1 <= x0) x1 = std::min(srcW, x0 + 1);

            uint64_t sumR = 0, sumG = 0, sumB = 0, sumA = 0, count = 0;
            for (int sy = y0; sy < y1; ++sy) {
                const size_t rowBase = static_cast<size_t>(sy) * static_cast<size_t>(srcW) * 4u;
                for (int sx = x0; sx < x1; ++sx) {
                    const size_t si = rowBase + static_cast<size_t>(sx) * 4u;
                    sumR += src[si + 0];
                    sumG += src[si + 1];
                    sumB += src[si + 2];
                    sumA += src[si + 3];
                    ++count;
                }
            }
            const size_t di = (static_cast<size_t>(dy) * static_cast<size_t>(dstW) + static_cast<size_t>(dx)) * 4u;
            if (count > 0) {
                outRgba[di + 0] = static_cast<uint8_t>(sumR / count);
                outRgba[di + 1] = static_cast<uint8_t>(sumG / count);
                outRgba[di + 2] = static_cast<uint8_t>(sumB / count);
                outRgba[di + 3] = static_cast<uint8_t>(sumA / count);
            }
        }
    }
    return true;
}

void applyRoundedCornersAlpha(std::vector<uint8_t>& rgba, int w, int h, int radiusPx) {
    if (w <= 0 || h <= 0 || radiusPx <= 0) {
        return;
    }
    const size_t expected = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    if (rgba.size() < expected) {
        return;
    }
    const int r = std::min(radiusPx, std::min(w, h) / 2);
    if (r <= 0) {
        return;
    }
    const float rf = static_cast<float>(r);
    for (int y = 0; y < h; ++y) {
        float dy = 0.0f;
        if (y < r) {
            dy = (rf - 0.5f) - static_cast<float>(y);
        } else if (y >= h - r) {
            dy = static_cast<float>(y) - (static_cast<float>(h - r) - 0.5f);
        } else {
            continue;
        }
        for (int x = 0; x < w; ++x) {
            float dx = 0.0f;
            if (x < r) {
                dx = (rf - 0.5f) - static_cast<float>(x);
            } else if (x >= w - r) {
                dx = static_cast<float>(x) - (static_cast<float>(w - r) - 0.5f);
            } else {
                continue;
            }
            const float dist = std::sqrt(dx * dx + dy * dy);
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
            if (dist >= rf) {
                rgba[idx + 3] = 0;
            } else if (dist > rf - 1.2f) {
                const float alphaScale = std::max(0.0f, std::min(1.0f, (rf - dist) / 1.2f));
                rgba[idx + 3] = static_cast<uint8_t>(static_cast<float>(rgba[idx + 3]) * alphaScale);
            }
        }
    }
}

bool decodePngChatImage(const std::vector<uint8_t>& raw,
                        int maxW,
                        int maxH,
                        int& outW,
                        int& outH,
                        std::vector<uint8_t>& outRgba) {
    int srcW = 0;
    int srcH = 0;
    uint8_t* rawPtr = nullptr;
    size_t rawSize = 0;
    if (!decodePngRawRgba(raw, srcW, srcH, rawPtr, rawSize)) {
        return false;
    }
    // Wrap in RAII immediately outside setjmp scope (IMG-5).
    std::unique_ptr<uint8_t, decltype(&std::free)> rawGuard(rawPtr, &std::free);

    int dstW = srcW;
    int dstH = srcH;
    computeFittedImageSize(srcW, srcH, maxW, maxH, dstW, dstH);

    bool ok = false;
    try {
        if (dstW == srcW && dstH == srcH) {
            outRgba.assign(rawGuard.get(), rawGuard.get() + rawSize);
            ok = true;
        } else {
            ok = downsampleRgbaBox(rawGuard.get(), srcW, srcH, dstW, dstH, outRgba);
        }
    } catch (...) {
        outRgba.clear();
        return false;
    }
    if (!ok) {
        outRgba.clear();
        return false;
    }

    outW = dstW;
    outH = dstH;
    applyRoundedCornersAlpha(outRgba, outW, outH, std::min(8, std::min(outW, outH) / 4));
    return true;
}

}  // namespace pscordia
