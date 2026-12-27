#pragma once

#include "pscordia/discord/models.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace pscordia {

static constexpr int kChatImageMaxPixels = 8 * 1024 * 1024;  // 8 MP hard cap against PNG bombs
static constexpr int kChatImageMaxDim = 4096;

std::string chatImageCacheKey(const MessageAttachment& att);

bool isAllowedDiscordImageUrl(const std::string& url, std::string* outHost = nullptr);

std::string buildSafeDiscordImageUrl(const MessageAttachment& att, int maxW = 480, int maxH = 320);

void computeFittedImageSize(int srcW, int srcH, int maxW, int maxH, int& outW, int& outH);

bool downsampleRgbaBox(const uint8_t* src,
                       int srcW,
                       int srcH,
                       int dstW,
                       int dstH,
                       std::vector<uint8_t>& outRgba);

void applyRoundedCornersAlpha(std::vector<uint8_t>& rgba, int w, int h, int radiusPx = 8);

bool decodePngChatImage(const std::vector<uint8_t>& raw,
                        int maxW,
                        int maxH,
                        int& outW,
                        int& outH,
                        std::vector<uint8_t>& outRgba);

}  // namespace pscordia
