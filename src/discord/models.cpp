#include "pscordia/discord/models.hpp"

#include <algorithm>
#include <cctype>

namespace pscordia {

namespace {

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string safeJsonString(const nlohmann::json& j, const char* key, size_t maxLen) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) {
        return {};
    }
    std::string s = j[key].get<std::string>();
    if (s.size() > maxLen) {
        s.resize(maxLen);
    }
    return s;
}

std::string safeJsonUrl(const nlohmann::json& j, const char* key, size_t maxLen) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) {
        return {};
    }
    std::string s = j[key].get<std::string>();
    // Reject oversized URLs instead of truncating signed query parameters (IMG-8).
    if (s.size() > maxLen) {
        return {};
    }
    return s;
}

int safeJsonDim(const nlohmann::json& j, const char* key) {
    if (!j.is_object() || !j.contains(key)) {
        return 0;
    }
    const auto& v = j[key];
    if (v.is_boolean() || !v.is_number_integer()) {
        return 0;
    }
    const int64_t n = v.get<int64_t>();
    if (n <= 0 || n > 16384) {
        return 0;
    }
    return static_cast<int>(n);
}

bool hasImageExtension(const std::string& pathOrName) {
    const size_t q = pathOrName.find_first_of("?#");
    std::string clean = (q == std::string::npos) ? pathOrName : pathOrName.substr(0, q);
    const size_t dot = clean.rfind('.');
    if (dot == std::string::npos) {
        return false;
    }
    const std::string ext = lowerAscii(clean.substr(dot));
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".gif";
}

bool detectAttachmentIsImage(const std::string& contentType,
                             const std::string& filename,
                             const std::string& url,
                             const std::string& proxyUrl,
                             int width,
                             int height) {
    const std::string ct = lowerAscii(contentType);
    if (ct.rfind("image/", 0) == 0) {
        return ct.rfind("image/svg", 0) != 0;
    }
    if (ct.rfind("video/", 0) == 0 || ct.rfind("audio/", 0) == 0) {
        return false;
    }
    if (hasImageExtension(filename) || hasImageExtension(url) || hasImageExtension(proxyUrl)) {
        return true;
    }
    return width > 0 && height > 0;
}

}  // namespace

const char* connectionStatusLabel(ConnectionStatus status) {
    switch (status) {
        case ConnectionStatus::Disconnected: return "Desconectado";
        case ConnectionStatus::Connecting:   return "Conectando...";
        case ConnectionStatus::Connected:    return "Conectado";
        case ConnectionStatus::Reconnecting: return "Reconectando...";
        case ConnectionStatus::Error:        return "Error";
    }
    return "Desconectado";
}

const char* voiceStatusLabel(VoiceStatus status) {
    switch (status) {
        case VoiceStatus::Disconnected: return "Voz inactiva";
        case VoiceStatus::Connecting:   return "Conectando voz...";
        case VoiceStatus::Handshaking:  return "Negociando DAVE/UDP...";
        case VoiceStatus::Connected:    return "En llamada";
        case VoiceStatus::Error:        return "Error de voz";
    }
    return "Voz inactiva";
}

const char* streamStatusLabel(StreamStatus status) {
    switch (status) {
        case StreamStatus::Idle:         return "Stream inactivo";
        case StreamStatus::Connecting:   return "Conectando stream...";
        case StreamStatus::Watching:     return "Viendo stream";
        case StreamStatus::Broadcasting: return "Go Live activo";
        case StreamStatus::Error:        return "Error de stream";
    }
    return "Stream inactivo";
}

nlohmann::json toJson(const UserSelf& u) {
    return {
        {"id", u.id},
        {"username", u.username},
        {"global_name", u.globalName},
        {"discriminator", u.discriminator},
        {"avatar", u.avatar}
    };
}

UserSelf userSelfFromJson(const nlohmann::json& j) {
    UserSelf u;
    u.id = j.value("id", "");
    u.username = j.value("username", "");
    u.globalName = j.value("global_name", "");
    u.discriminator = j.value("discriminator", "0");
    u.avatar = j.value("avatar", "");
    return u;
}

nlohmann::json toJson(const Guild& g) {
    return {{"id", g.id}, {"name", g.name}};
}

Guild guildFromJson(const nlohmann::json& j) {
    Guild g;
    g.id = j.value("id", "");
    g.name = j.value("name", "");
    return g;
}

nlohmann::json toJson(const Channel& c) {
    return {
        {"id", c.id},
        {"guild_id", c.guildId},
        {"name", c.name},
        {"type", static_cast<int>(c.type)},
        {"position", c.position}
    };
}

Channel channelFromJson(const nlohmann::json& j) {
    Channel c;
    c.id = j.value("id", "");
    c.guildId = j.value("guild_id", "");
    c.name = j.value("name", "");
    c.type = static_cast<ChannelType>(j.value("type", -1));
    c.position = j.value("position", 0);
    return c;
}

nlohmann::json toJson(const MessageAttachment& a) {
    return {
        {"id", a.id},
        {"filename", a.filename},
        {"url", a.url},
        {"proxy_url", a.proxyUrl},
        {"content_type", a.contentType},
        {"width", a.width},
        {"height", a.height},
        {"is_image", a.isImage}
    };
}

MessageAttachment messageAttachmentFromJson(const nlohmann::json& j) {
    MessageAttachment a;
    if (!j.is_object()) {
        return a;
    }
    a.id = safeJsonString(j, "id", 128);
    a.filename = safeJsonString(j, "filename", 128);
    a.url = safeJsonUrl(j, "url", kMaxAttachmentUrlLen);
    a.proxyUrl = safeJsonUrl(j, "proxy_url", kMaxAttachmentUrlLen);
    a.contentType = safeJsonString(j, "content_type", 64);
    a.width = safeJsonDim(j, "width");
    a.height = safeJsonDim(j, "height");
    if (j.contains("is_image") && j["is_image"].is_boolean()) {
        a.isImage = j["is_image"].get<bool>();
    } else {
        a.isImage = detectAttachmentIsImage(a.contentType, a.filename, a.url, a.proxyUrl, a.width, a.height);
    }
    return a;
}

std::vector<MessageAttachment> extractDiscordAttachments(const nlohmann::json& msgObj, const std::string& msgId) {
    std::vector<MessageAttachment> out;
    if (!msgObj.is_object()) {
        return out;
    }

    auto alreadyHasUrl = [&](const std::string& u, const std::string& p) -> bool {
        for (const auto& existing : out) {
            if (!p.empty() && (existing.proxyUrl == p || existing.url == p)) return true;
            if (!u.empty() && (existing.url == u || existing.proxyUrl == u)) return true;
        }
        return false;
    };

    if (msgObj.contains("attachments") && msgObj["attachments"].is_array()) {
        size_t idx = 0;
        for (const auto& item : msgObj["attachments"]) {
            if (out.size() >= kMaxAttachmentsPerMessage) break;
            if (!item.is_object()) continue;
            MessageAttachment a;
            a.id = safeJsonString(item, "id", 128);
            if (a.id.empty()) {
                a.id = "att:" + msgId + ":" + std::to_string(idx);
            }
            a.filename = safeJsonString(item, "filename", 128);
            a.url = safeJsonUrl(item, "url", kMaxAttachmentUrlLen);
            a.proxyUrl = safeJsonUrl(item, "proxy_url", kMaxAttachmentUrlLen);
            a.contentType = safeJsonString(item, "content_type", 64);
            a.width = safeJsonDim(item, "width");
            a.height = safeJsonDim(item, "height");
            a.isImage = detectAttachmentIsImage(a.contentType, a.filename, a.url, a.proxyUrl, a.width, a.height);
            ++idx;
            if (a.url.empty() && a.proxyUrl.empty()) continue;
            if (alreadyHasUrl(a.url, a.proxyUrl)) continue;
            out.push_back(std::move(a));
        }
    }

    if (out.size() < kMaxAttachmentsPerMessage && msgObj.contains("embeds") && msgObj["embeds"].is_array()) {
        size_t idx = 0;
        for (const auto& emb : msgObj["embeds"]) {
            if (out.size() >= kMaxAttachmentsPerMessage) break;
            if (!emb.is_object()) continue;
            const char* fields[2] = { "image", "thumbnail" };
            for (const char* f : fields) {
                if (out.size() >= kMaxAttachmentsPerMessage) break;
                if (!emb.contains(f) || !emb[f].is_object()) continue;
                const auto& img = emb[f];
                MessageAttachment a;
                a.url = safeJsonUrl(img, "url", kMaxAttachmentUrlLen);
                a.proxyUrl = safeJsonUrl(img, "proxy_url", kMaxAttachmentUrlLen);
                if (a.url.empty() && a.proxyUrl.empty()) continue;
                if (alreadyHasUrl(a.url, a.proxyUrl)) continue;
                a.id = "emb:" + msgId + ":" + std::to_string(idx++);
                a.filename = "embed.png";
                a.width = safeJsonDim(img, "width");
                a.height = safeJsonDim(img, "height");
                a.isImage = true;
                out.push_back(std::move(a));
            }
        }
    }

    return out;
}

std::string fallbackAttachmentSummary(const std::vector<MessageAttachment>& atts) {
    if (atts.empty()) {
        return {};
    }
    for (const auto& a : atts) {
        if (a.isImage) {
            return {};
        }
    }
    if (!atts.front().filename.empty()) {
        return "[Adjunto: " + atts.front().filename + "]";
    }
    return "[Adjunto]";
}

nlohmann::json toJson(const Message& m) {
    nlohmann::json atts = nlohmann::json::array();
    const size_t n = std::min(m.attachments.size(), kMaxAttachmentsPerMessage);
    for (size_t i = 0; i < n; ++i) {
        atts.push_back(toJson(m.attachments[i]));
    }
    return {
        {"id", m.id},
        {"channel_id", m.channelId},
        {"author_id", m.authorId},
        {"author_name", m.authorName},
        {"content", m.content},
        {"timestamp", m.timestamp},
        {"author_avatar", m.authorAvatar},
        {"guild_id", m.guildId},
        {"attachments", std::move(atts)}
    };
}

Message messageFromJson(const nlohmann::json& j) {
    Message m;
    if (!j.is_object()) {
        return m;
    }
    m.id = safeJsonString(j, "id", 128);
    m.channelId = safeJsonString(j, "channel_id", 128);
    m.authorId = safeJsonString(j, "author_id", 128);
    m.authorName = safeJsonString(j, "author_name", 128);
    m.content = safeJsonString(j, "content", 4096);
    m.timestamp = safeJsonString(j, "timestamp", 64);
    m.authorAvatar = safeJsonString(j, "author_avatar", 128);
    m.guildId = safeJsonString(j, "guild_id", 128);
    if (j.contains("attachments") && j["attachments"].is_array()) {
        for (const auto& item : j["attachments"]) {
            if (m.attachments.size() >= kMaxAttachmentsPerMessage) break;
            if (!item.is_object()) continue;
            MessageAttachment a = messageAttachmentFromJson(item);
            if (!a.url.empty() || !a.proxyUrl.empty()) {
                m.attachments.push_back(std::move(a));
            }
        }
    }
    return m;
}

nlohmann::json toJson(const VoiceSpeaker& s) {
    return {
        {"user_id", s.userId},
        {"display_name", s.displayName},
        {"avatar", s.avatar},
        {"ssrc", s.ssrc},
        {"speaking", s.speaking},
        {"self_mute", s.selfMute},
        {"self_deaf", s.selfDeaf},
        {"self_stream", s.selfStream},
        {"local_volume", s.localVolume},
        {"local_muted", s.localMuted}
    };
}

VoiceSpeaker voiceSpeakerFromJson(const nlohmann::json& j) {
    VoiceSpeaker s;
    s.userId = j.value("user_id", "");
    s.displayName = j.value("display_name", "");
    s.avatar = j.value("avatar", "");
    s.ssrc = j.value("ssrc", static_cast<uint32_t>(0));
    s.speaking = j.value("speaking", false);
    s.selfMute = j.value("self_mute", false);
    s.selfDeaf = j.value("self_deaf", false);
    s.selfStream = j.value("self_stream", false);
    s.localVolume = j.value("local_volume", 100);
    s.localMuted = j.value("local_muted", false);
    return s;
}

nlohmann::json toJson(const ActiveStream& s) {
    return {
        {"stream_key", s.streamKey},
        {"guild_id", s.guildId},
        {"channel_id", s.channelId},
        {"user_id", s.userId},
        {"username", s.username}
    };
}

ActiveStream activeStreamFromJson(const nlohmann::json& j) {
    ActiveStream s;
    s.streamKey = j.value("stream_key", "");
    s.guildId = j.value("guild_id", "");
    s.channelId = j.value("channel_id", "");
    s.userId = j.value("user_id", "");
    s.username = j.value("username", "");
    return s;
}

}  // namespace pscordia
