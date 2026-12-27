#include "pscordia/ui/app_ui.hpp"
#include "pscordia/discord/qrcodegen.hpp"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace pscordia {

// Minimal host-only stubs so app_ui.cpp links cleanly without libcurl
AvatarCache::~AvatarCache() = default;
SDL_Texture* AvatarCache::get(const std::string& /*userId*/) const {
    return nullptr;
}
ChatImageCache::~ChatImageCache() = default;
ChatImageCache::TextureView ChatImageCache::get(const std::string& /*key*/) const {
    return {};
}
bool ChatImageCache::hasFailed(const std::string& /*key*/) const {
    return false;
}

}  // namespace pscordia

namespace {

using namespace pscordia;

std::string framePath(const std::string& dir, const std::string& prefix, int idx) {
    std::ostringstream oss;
    oss << dir << "/" << prefix << "_" << std::setw(4) << std::setfill('0') << idx << ".bmp";
    return oss.str();
}

void buildQrModules(const std::string& url, RemoteAuthSnapshot& out) {
    out.status = RemoteAuthStatus::ReadyForScan;
    out.qrUrl = url;
    try {
        const auto qr = qrcodegen::QrCode::encodeText(url.c_str(), qrcodegen::QrCode::Ecc::MEDIUM);
        const int sz = qr.getSize();
        out.qrSize = sz;
        out.qrModules.assign(static_cast<size_t>(sz * sz), 0);
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                out.qrModules[static_cast<size_t>(y * sz + x)] = qr.getModule(x, y) ? 1 : 0;
            }
        }
    } catch (...) {
        out.status = RemoteAuthStatus::Error;
    }
}

UiViewState makeDemoState() {
    UiViewState s;
    s.daemonConnected = true;
    s.daemonIsExternal = true;
    s.uiSpanish = false;
    s.uiTheme = UiTheme::Blurple;
    s.showMembersPanel = true;
    s.autoOpenStage = true;
    s.audioOutputPort = AudioOutPortPreference::Personal;
    s.streamQuality = StreamQualityPreset::Balanced720p60;
    s.activePane = UiPane::Channels;
    s.selectedGuildIdx = 1;
    s.selectedChannelIdx = 1;

    auto& sn = s.snapshot;
    sn.configLoaded = true;
    sn.gatewayStatus = ConnectionStatus::Connected;
    sn.voiceStatus = VoiceStatus::Connected;
    sn.daveEnabled = true;
    sn.daveActive = true;
    sn.micMuted = false;
    sn.micRms = 0.06f;
    sn.rxRms = 0.08f;

    sn.selfUser = { "1001", "kaito_ps4", "Kaito", "0", "" };
    sn.activeGuildId = "2001";
    sn.activeChannelId = "3002";
    sn.voiceGuildId = "2001";
    sn.voiceChannelId = "3005";
    sn.voiceChannelName = "Boss Rush VC";

    sn.guilds = {
        { "2001", "PS4 Homebrew" },
        { "2002", "Soulsborne Co-op" },
        { "2003", "PSCordia Hub" },
        { "2004", "Retro Lounge" },
        { "2005", "Speedrun Club" }
    };

    sn.channels = {
        { "3001", "2001", "general", ChannelType::GuildText, 0 },
        { "3002", "2001", "elden-ring-coop", ChannelType::GuildText, 1 },
        { "3003", "2001", "homebrew-showcase", ChannelType::GuildText, 2 },
        { "3004", "2001", "setup-help", ChannelType::GuildText, 3 },
        { "3005", "2001", "Boss Rush VC", ChannelType::GuildVoice, 4 },
        { "3006", "2001", "Chill Lounge", ChannelType::GuildVoice, 5 },
        { "3007", "2001", "Streaming Room", ChannelType::GuildVoice, 6 }
    };

    sn.speakers = {
        { "1001", "Kaito", "", 111, true, false, false, false, 100, false },
        { "1002", "Mina", "", 222, true, false, false, true, 110, false },
        { "1003", "Riku", "", 333, false, false, false, false, 90, false },
        { "1004", "Sora", "", 444, false, true, false, false, 100, false }
    };

    sn.availableStreams = {
        { "guild:2001:3005:1002", "2001", "3005", "1002", "Mina" }
    };

    sn.messages = {
        { "4001", "3002", "1002", "Mina", "Anyone down for Malenia co-op tonight? Just launched Go Live on my PC so you can watch the build.", "2026-12-26T21:11:04.000Z" },
        { "4002", "3002", "1001", "Kaito", "> Running FW 12.52 GoldHEN with the PSCD00002 background daemon active", "2026-12-26T21:12:18.000Z" },
        { "4003", "3002", "1001", "Kaito", "Joining VC now! Voice stays crystal clear right inside Elden Ring.", "2026-12-26T21:12:25.000Z" },
        { "4004", "3002", "1003", "Riku", "Audio chime tester in v1.6.0 fixed my DS4 headset output in literally 2 seconds.", "2026-12-26T21:13:40.000Z" },
        { "4005", "3002", "1001", "Kaito", "```\n[DAEMON] PSCD00002 active · DAVE E2EE: ON\n[PRESENCE] Playing ELDEN RING (25,577 detectable games)\n```", "2026-12-26T21:14:52.000Z" },
        { "4006", "3002", "1004", "Sora", "Also loving the new PlayStation Blue theme and live members sidebar!", "2026-12-26T21:15:19.000Z" }
    };

    buildQrModules("http://192.168.1.42:8088", s.qrAuth);
    return s;
}

}  // namespace

int main(int argc, char* argv[]) {
    const std::string outDir = (argc > 1) ? argv[1] : "/tmp/psc_media";
    const std::string fontPath = (argc > 2) ? argv[2] : "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
    const std::string logoPath = (argc > 3) ? argv[3] : "assets/ps4/assets/logo.bmp";

    std::filesystem::create_directories(outDir);

    AppUi ui;
    if (!ui.init(fontPath, logoPath)) {
        std::fprintf(stderr, "Failed to initialize AppUi for demo render\n");
        return 1;
    }

    // 1. Static showcase PNG sources (1920x1080 BMPs)
    {
        UiViewState st = makeDemoState();
        st.demoAnimTimeOverride = 1.2f;
        ui.render(st, nullptr);
        ui.saveScreenshotBmp(outDir + "/chat.bmp");
    }
    {
        UiViewState st = makeDemoState();
        st.voiceStageMode = true;
        st.selectedParticipantIdx = 1;  // Highlight Mina (LIVE streamer)
        st.demoAnimTimeOverride = 1.15f;
        ui.render(st, nullptr);
        ui.saveScreenshotBmp(outDir + "/voice.bmp");
    }
    {
        UiViewState st = makeDemoState();
        st.showSettingsOverlay = true;
        st.selectedSettingIdx = 1;  // Highlight Theme & Accent Color swatches
        st.uiTheme = UiTheme::PsBlue;
        st.settingsNotice = "Theme updated: psblue  |  Audio test chime ready on [X]";
        st.demoAnimTimeOverride = 1.2f;
        st.demoOverlayFadeOverride = 1.0f;
        ui.render(st, nullptr);
        ui.saveScreenshotBmp(outDir + "/settings.bmp");
    }
    {
        UiViewState st = makeDemoState();
        st.showQrLoginOverlay = true;
        st.loginEmail = "kaito@example.com";
        st.loginPassword = "demo_password_hidden";
        st.demoAnimTimeOverride = 1.2f;
        st.demoOverlayFadeOverride = 1.0f;
        ui.render(st, nullptr);
        ui.saveScreenshotBmp(outDir + "/login.bmp");
    }

    // 2. Animated 10-second tour (150 frames @ 15 fps)
    constexpr int kTotalFrames = 150;
    const UiTheme kThemeCycle[5] = {
        UiTheme::Blurple, UiTheme::Midnight, UiTheme::PsBlue, UiTheme::Emerald, UiTheme::Crimson
    };

    for (int f = 0; f < kTotalFrames; ++f) {
        const float t = static_cast<float>(f) / 15.0f;
        UiViewState st = makeDemoState();
        st.demoAnimTimeOverride = t;
        st.snapshot.micRms = 0.03f + 0.05f * std::abs(std::sin(t * 4.5f));
        st.snapshot.rxRms = 0.04f + 0.07f * std::abs(std::sin(t * 3.8f + 0.9f));

        if (f < 45) {
            // Scene 1: 4-column Chat view navigating channels
            st.selectedChannelIdx = (f < 15) ? 0 : ((f < 30) ? 1 : 4);
            st.snapshot.speakers[1].speaking = ((f / 8) % 2 == 0);
        } else if (f < 85) {
            // Scene 2: Settings overlay cycling live themes
            const int local = f - 45;
            st.showSettingsOverlay = true;
            st.selectedSettingIdx = 1;
            st.demoOverlayFadeOverride = std::min(1.0f, static_cast<float>(local) / 8.0f);
            const int tIdx = std::min(4, local / 8);
            st.uiTheme = kThemeCycle[tIdx];
            st.settingsNotice = std::string("Live theme preview: ") + uiThemeToString(st.uiTheme);
        } else if (f < 125) {
            // Scene 3: 3x2 Voice Stage Grid with pulsing speakers
            const int local = f - 85;
            st.voiceStageMode = true;
            st.uiTheme = UiTheme::Blurple;
            st.selectedParticipantIdx = (local < 14) ? 0 : ((local < 28) ? 1 : 2);
            st.snapshot.speakers[0].speaking = ((local / 6) % 2 == 0);
            st.snapshot.speakers[1].speaking = ((local / 5) % 2 == 1);
            st.snapshot.speakers[2].speaking = (local >= 24);
        } else {
            // Scene 4: Email/2FA + Wi-Fi QR Login modal
            const int local = f - 125;
            st.showQrLoginOverlay = true;
            st.demoOverlayFadeOverride = std::min(1.0f, static_cast<float>(local) / 6.0f);
            st.loginEmail = "kaito@example.com";
            st.loginPassword = "demo_password_hidden";
        }

        ui.render(st, nullptr);
        ui.saveScreenshotBmp(framePath(outDir, "tour", f));
    }

    ui.shutdown();
    std::printf("Rendered 4 static BMPs + %d tour frames into %s\n", kTotalFrames, outDir.c_str());
    return 0;
}
