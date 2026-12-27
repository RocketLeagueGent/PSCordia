#include "pscordia/core/config.hpp"
#include "pscordia/core/spsc_ring_buffer.hpp"
#include "pscordia/ipc/ipc_protocol.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>

int main() {
    using namespace pscordia;

    // 1. SpscRingBuffer round-trip
    SpscRingBuffer<int16_t, 1024> rb;
    int16_t in[256];
    int16_t out[256];
    for (int i = 0; i < 256; ++i) in[i] = static_cast<int16_t>(i - 128);
    assert(rb.push(in, 256) == 256);
    assert(rb.availableRead() == 256);
    assert(rb.pop(out, 256) == 256);
    assert(std::memcmp(in, out, sizeof(in)) == 0);

    // 2. IPC State Snapshot round-trip
    DaemonStateSnapshot s;
    s.configLoaded = true;
    s.gatewayStatus = ConnectionStatus::Connected;
    s.voiceStatus = VoiceStatus::Connected;
    s.daveEnabled = true;
    s.daveActive = true;
    s.selfUser.id = "123";
    s.selfUser.username = "ps4player";
    s.guilds.push_back(Guild{"1", "PSCordia Guild"});
    s.channels.push_back(Channel{"10", "1", "general", ChannelType::GuildText, 0});
    s.channels.push_back(Channel{"20", "1", "Sala PS4", ChannelType::GuildVoice, 1});

    const auto jsonSnap = ipc::makeEventStateSnapshot(s);
    const auto parsed = ipc::parseStateSnapshot(jsonSnap);
    assert(parsed.configLoaded == true);
    assert(parsed.gatewayStatus == ConnectionStatus::Connected);
    assert(parsed.voiceStatus == VoiceStatus::Connected);
    assert(parsed.guilds.size() == 1 && parsed.guilds[0].name == "PSCordia Guild");
    assert(parsed.channels.size() == 2 && parsed.channels[1].isVoiceLike());

    // 3. StreamConfig presets & save/load round-trip
    assert(std::strcmp(streamQualityToString(StreamQualityPreset::Balanced720p60), "720p60") == 0);
    assert(std::strcmp(streamQualityToString(StreamQualityPreset::LowBandwidth720p60), "720p60_low") == 0);
    assert(std::strcmp(streamQualityToString(StreamQualityPreset::Smooth540p60), "540p60") == 0);
    assert(std::strcmp(streamQualityToString(StreamQualityPreset::Pro1080p60), "1080p60") == 0);
    assert(parseStreamQuality("720p60_low") == StreamQualityPreset::LowBandwidth720p60);
    assert(parseStreamQuality("540p60") == StreamQualityPreset::Smooth540p60);
    assert(parseStreamQuality("1080p60") == StreamQualityPreset::Pro1080p60);
    assert(parseStreamQuality("unknown_value") == StreamQualityPreset::Balanced720p60);

    int w = 0, h = 0, fps = 0, kbps = 0;
    resolveStreamQualityParams(StreamQualityPreset::Pro1080p60, w, h, fps, kbps);
    assert(w == 1920 && h == 1080 && fps == 60 && kbps == 6000);
    resolveStreamQualityParams(StreamQualityPreset::Smooth540p60, w, h, fps, kbps);
    assert(w == 960 && h == 540 && fps == 60 && kbps == 2000);

    const std::string tmpCfg = "pscordia_test_stream_cfg.json";
    {
        AppConfig cfg;
        cfg.token = "dummy_test_token";
        cfg.stream.quality = StreamQualityPreset::LowBandwidth720p60;
        cfg.stream.externalSourceUrl = "http://127.0.0.1:8080/video.h264";
        std::string err;
        assert(saveConfig(tmpCfg, cfg, err));

        AppConfig loaded;
        assert(loadConfig(tmpCfg, loaded, err));
        assert(loaded.stream.quality == StreamQualityPreset::LowBandwidth720p60);
        assert(loaded.stream.externalSourceUrl == "http://127.0.0.1:8080/video.h264");
    }
    {
        std::ofstream legacy(tmpCfg, std::ios::binary | std::ios::trunc);
        legacy << R"({"token":"legacy_tok","account_type":"user"})";
        legacy.close();
        AppConfig loaded;
        std::string err;
        assert(loadConfig(tmpCfg, loaded, err));
        assert(loaded.stream.quality == StreamQualityPreset::Balanced720p60);
        assert(loaded.stream.externalSourceUrl.empty());
        assert(loaded.audio.vadThreshold > 0.021f && loaded.audio.vadThreshold < 0.023f);
    }

    // 4. Default Voice port, all 5 audio port round-trips & audio_diag IPC event
    assert(AppConfig{}.audio.outputPort == AudioOutPortPreference::Voice);
    {
        std::ofstream legacyNoPort(tmpCfg, std::ios::binary | std::ios::trunc);
        legacyNoPort << R"({"token":"legacy_tok","account_type":"user","audio":{}})";
        legacyNoPort.close();
        AppConfig loaded;
        std::string err;
        assert(loadConfig(tmpCfg, loaded, err));
        assert(loaded.audio.outputPort == AudioOutPortPreference::Voice);
    }
    assert(std::strcmp(audioOutPortToString(AudioOutPortPreference::Aux), "aux") == 0);
    {
        constexpr AudioOutPortPreference kAllPorts[5] = {
            AudioOutPortPreference::Voice,
            AudioOutPortPreference::Main,
            AudioOutPortPreference::Bgm,
            AudioOutPortPreference::Personal,
            AudioOutPortPreference::Aux
        };
        for (AudioOutPortPreference port : kAllPorts) {
            AppConfig pCfg;
            pCfg.token = "dummy_port_token";
            pCfg.audio.outputPort = port;
            std::string err;
            assert(saveConfig(tmpCfg, pCfg, err));

            AppConfig loaded;
            assert(loadConfig(tmpCfg, loaded, err));
            assert(loaded.audio.outputPort == port);
        }
    }
    {
        const auto diagEv = ipc::makeEventAudioDiag("req=127 act=127 pk=1024");
        assert(diagEv.value("event", "") == "audio_diag");
        assert(diagEv.value("status", "") == "req=127 act=127 pk=1024");
    }

    // 5. Message avatar/guildId & notificationsEnabled round-trip
    {
        Message m{"9001", "8001", "7001", "zenjitsu.", "hola!", "2026-12-26T22:00:00.000Z", "a_hash123", "6001"};
        const auto mj = toJson(m);
        const auto mp = messageFromJson(mj);
        assert(mp.authorAvatar == "a_hash123");
        assert(mp.guildId == "6001");
    }
    {
        AppConfig nCfg;
        assert(nCfg.notificationsEnabled == true);
        nCfg.token = "dummy_notif_token";
        nCfg.notificationsEnabled = false;
        std::string err;
        assert(saveConfig(tmpCfg, nCfg, err));

        AppConfig loaded;
        assert(loadConfig(tmpCfg, loaded, err));
        assert(loaded.notificationsEnabled == false);
    }
    std::remove(tmpCfg.c_str());

    std::cout << "PSCordia core & IPC tests passed!" << std::endl;
    return 0;
}
