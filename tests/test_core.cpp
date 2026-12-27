#include "pscordia/core/config.hpp"
#include "pscordia/core/spsc_ring_buffer.hpp"
#include "pscordia/ipc/audio_frame_bridge.hpp"
#include "pscordia/ipc/ipc_protocol.hpp"
#include "pscordia/platform/ps4_audio.hpp"
#include "pscordia/platform/ps4_video_capture.hpp"
#include "pscordia/voice/dave_session.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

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

    // 6. M1: Single volume scaling through Ps4Audio relay (10000 -> 5000 -> 5000, NOT 2500)
    {
        Ps4Audio daemonAudio;
        Ps4Audio uiAudio;
        AudioConfig daemonCfg;
        daemonCfg.outputVolume = 0.5f;
        AudioConfig uiCfg;
        uiCfg.outputVolume = 1.0f;

        std::atomic<int> firstRelayedSample{0};
        std::atomic<bool> gotRelayed{false};
        std::atomic<int> finalUiSample{0};
        std::atomic<bool> gotUiOutput{false};

        uiAudio.setExternalPlaybackSink([&](const int16_t* pcm, uint32_t frames) {
            if (frames > 0 && pcm[0] != 0 && !gotUiOutput.load(std::memory_order_acquire)) {
                finalUiSample.store(pcm[0], std::memory_order_relaxed);
                gotUiOutput.store(true, std::memory_order_release);
            }
            return true;
        });
        daemonAudio.setExternalPlaybackSink([&](const int16_t* pcm, uint32_t frames) {
            if (frames > 0 && pcm[0] != 0 && !gotRelayed.load(std::memory_order_acquire)) {
                firstRelayedSample.store(pcm[0], std::memory_order_relaxed);
                gotRelayed.store(true, std::memory_order_release);
            }
            return uiAudio.writeRawStereoSamples(pcm, static_cast<size_t>(frames) * 2u);
        });
        assert(uiAudio.init(1, uiCfg, false, false));
        assert(daemonAudio.init(1, daemonCfg, false, true));

        std::vector<int16_t> frame(Ps4Audio::kOpusFrameSamples * 2u, 10000);
        assert(daemonAudio.writePlaybackFrame48kStereo(frame.data()));
        for (int i = 0; i < 100 && (!gotRelayed.load(std::memory_order_acquire) || !gotUiOutput.load(std::memory_order_acquire)); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(gotRelayed.load(std::memory_order_acquire));
        assert(firstRelayedSample.load(std::memory_order_relaxed) == 5000);
        assert(gotUiOutput.load(std::memory_order_acquire));
        assert(finalUiSample.load(std::memory_order_relaxed) == 5000);

        daemonAudio.setExternalPlaybackSink(nullptr);
        uiAudio.setExternalPlaybackSink(nullptr);
        daemonAudio.shutdown();
        uiAudio.shutdown();
    }

    // 7. A1/M2: AudioFrameServer ephemeral port & lease expiry (<=75ms internal lease)
    {
        AudioFrameServer srv;
        assert(srv.start(0));
        const uint16_t testAudioPort = srv.boundPort();
        assert(testAudioPort > 0);

        const int cfd = socket(AF_INET, SOCK_STREAM, 0);
        assert(cfd >= 0);
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(testAudioPort);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(cfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

        const uint32_t ack[2] { kAudioAckMagic, 1u };
        assert(send(cfd, ack, sizeof(ack), 0) == static_cast<ssize_t>(sizeof(ack)));
        for (int i = 0; i < 40 && !srv.hasClient(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(srv.hasClient());

        // Stop sending ACKs; lease must expire quickly (~75ms internal lease).
        const auto startWait = std::chrono::steady_clock::now();
        while (srv.hasClient()) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startWait).count();
            assert(elapsed <= 200);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(!srv.hasClient());
        close(cfd);
        srv.stop();
    }

    // 8. A6/A7/A11: Capture restart after failure + HTTP 8-NAL burst final-NAL EOF + monotonic PTS
    {
        Ps4VideoCapture cap;
        std::atomic<bool> sawErr{false};
        assert(cap.start(
            1280, 720, 60, 4000,
            [](const uint8_t*, size_t, bool, uint64_t) {},
            [&](const std::string&) { sawErr.store(true); },
            "http://127.0.0.1:1/unreachable.h264",
            nullptr));
        for (int i = 0; i < 100 && !sawErr.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(sawErr.load());
        for (int i = 0; i < 50 && cap.isRunning(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(!cap.isRunning());

        // Build a loopback HTTP server sending SPS + PPS + IDR + 7 non-IDR slices (8 VCL AUs) + EOF.
        const int lsock = socket(AF_INET, SOCK_STREAM, 0);
        assert(lsock >= 0);
        int opt = 1;
        setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in laddr {};
        laddr.sin_family = AF_INET;
        laddr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &laddr.sin_addr);
        assert(bind(lsock, reinterpret_cast<sockaddr*>(&laddr), sizeof(laddr)) == 0);
        assert(listen(lsock, 1) == 0);
        socklen_t alen = sizeof(laddr);
        assert(getsockname(lsock, reinterpret_cast<sockaddr*>(&laddr), &alen) == 0);
        const uint16_t httpPort = ntohs(laddr.sin_port);

        std::thread httpSrv([lsock]() {
            const int c = accept(lsock, nullptr, nullptr);
            if (c >= 0) {
                char req[512];
                (void)recv(c, req, sizeof(req), 0);
                std::vector<uint8_t> body;
                auto pushNal = [&](std::initializer_list<uint8_t> bytes) {
                    static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
                    body.insert(body.end(), kSc, kSc + 4);
                    body.insert(body.end(), bytes.begin(), bytes.end());
                };
                pushNal({0x67, 0x42, 0x00, 0x1F}); // SPS (NAL 7)
                pushNal({0x68, 0xCE, 0x3C, 0x80}); // PPS (NAL 8)
                pushNal({0x65, 0x88, 0x84, 0x00}); // IDR (NAL 5, first_mb=0)
                for (int k = 0; k < 7; ++k) {
                    pushNal({0x41, 0x9A, static_cast<uint8_t>(k), 0x00}); // non-IDR (NAL 1, first_mb=0)
                }
                const std::string hdr =
                    "HTTP/1.1 200 OK\r\nContent-Type: video/h264\r\nConnection: close\r\n\r\n";
                (void)send(c, hdr.data(), hdr.size(), 0);
                (void)send(c, body.data(), body.size(), 0);
                close(c);
            }
            close(lsock);
        });

        std::atomic<int> readyCount{0};
        std::atomic<int> auCount{0};
        std::vector<uint64_t> ptsList;
        const bool restarted = cap.start(
            1280, 720, 60, 4000,
            [&](const uint8_t*, size_t, bool, uint64_t pts90k) {
                ptsList.push_back(pts90k);
                auCount.fetch_add(1);
            },
            nullptr,
            "http://127.0.0.1:" + std::to_string(httpPort) + "/video.h264",
            [&](const std::string&, int, int, int) { readyCount.fetch_add(1); });
        assert(restarted);
        for (int i = 0; i < 200 && cap.isRunning(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        httpSrv.join();
        cap.stop();

        assert(readyCount.load() == 1);
        assert(auCount.load() == 8);
        assert(ptsList.size() == 8);
        for (size_t i = 1; i < ptsList.size(); ++i) {
            assert(ptsList[i] > ptsList[i - 1]);
        }
        assert(ptsList[0] == 0 && ptsList[1] == 1500);
    }

    // 9. A1: Repeated PSAK counter with active PCM MUST NOT renew lease; 32-bit wraparound DOES renew.
    {
        AudioFrameServer srv;
        assert(srv.start(0));
        const uint16_t port = srv.boundPort();
        const int cfd = socket(AF_INET, SOCK_STREAM, 0);
        assert(cfd >= 0);
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(cfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

        const uint32_t initAck[2] { kAudioAckMagic, 0xFFFFFFFEu };
        assert(send(cfd, initAck, sizeof(initAck), 0) == static_cast<ssize_t>(sizeof(initAck)));
        for (int i = 0; i < 40 && !srv.hasClient(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(srv.hasClient());

        // Wraparound 0xFFFFFFFE -> 0 MUST be accepted as forward progress.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const uint32_t wrapAck[2] { kAudioAckMagic, 0u };
        assert(send(cfd, wrapAck, sizeof(wrapAck), 0) == static_cast<ssize_t>(sizeof(wrapAck)));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        assert(srv.hasClient());

        // Publish non-zero PCM grain and repeat stale seq=0 6x every 25ms (150ms > 75ms lease).
        std::vector<int16_t> pcm(256u * 2u, 1234);
        srv.publishStereoGrain(pcm.data(), 256u);
        for (int i = 0; i < 6; ++i) {
            (void)send(cfd, wrapAck, sizeof(wrapAck), MSG_NOSIGNAL);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        assert(!srv.hasClient());
        close(cfd);
        srv.stop();
    }

    // 10. C3 / A4: DaveSession fails closed without MLS & invalidates pre-reset transition IDs.
    {
        DaveSession dave;
        assert(!dave.init(1, 12345ULL, "1001", 777u));
        assert(dave.hasFailed());
        std::vector<uint8_t> out;
        const uint8_t sample[4] { 1, 2, 3, 4 };
        assert(!dave.encryptOpusFrame(777u, sample, sizeof(sample), out));

        DaveSession daveReset;
        daveReset.prepareProtocolTransition(17, 0);
        daveReset.reset();
        assert(!daveReset.executeTransition(17));
        assert(!daveReset.isPassthroughAuthorized());
    }

    // 11. A7 / A11: Chunked HTTP H.264 with split zero-chunk delivers 8/8 frames (PTS 0..10500) + EOF.
    {
        const int lsock = socket(AF_INET, SOCK_STREAM, 0);
        assert(lsock >= 0);
        int opt = 1;
        setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in laddr {};
        laddr.sin_family = AF_INET;
        laddr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &laddr.sin_addr);
        assert(bind(lsock, reinterpret_cast<sockaddr*>(&laddr), sizeof(laddr)) == 0);
        assert(listen(lsock, 1) == 0);
        socklen_t alen = sizeof(laddr);
        assert(getsockname(lsock, reinterpret_cast<sockaddr*>(&laddr), &alen) == 0);
        const uint16_t httpPort = ntohs(laddr.sin_port);

        std::thread chunkSrv([lsock]() {
            const int c = accept(lsock, nullptr, nullptr);
            if (c >= 0) {
                char req[512];
                (void)recv(c, req, sizeof(req), 0);
                std::vector<uint8_t> body;
                auto pushNal = [&](std::initializer_list<uint8_t> bytes) {
                    static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
                    body.insert(body.end(), kSc, kSc + 4);
                    body.insert(body.end(), bytes.begin(), bytes.end());
                };
                pushNal({0x67, 0x42, 0x00, 0x1F});
                pushNal({0x68, 0xCE, 0x3C, 0x80});
                pushNal({0x65, 0x88, 0x84, 0x00});
                for (int k = 0; k < 7; ++k) {
                    pushNal({0x41, 0x9A, static_cast<uint8_t>(k), 0x00});
                }
                char lenHex[32];
                std::snprintf(lenHex, sizeof(lenHex), "%lx\r\n", static_cast<unsigned long>(body.size()));
                const std::string hdr =
                    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: video/h264\r\n\r\n";
                (void)send(c, hdr.data(), hdr.size(), 0);
                (void)send(c, lenHex, std::strlen(lenHex), 0);
                (void)send(c, body.data(), body.size(), 0);
                (void)send(c, "\r\n0\r", 4, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                (void)send(c, "\n\r\n", 3, 0);
                close(c);
            }
            close(lsock);
        });

        Ps4VideoCapture cap;
        std::atomic<int> readyCount{0};
        std::atomic<bool> sawEof{false};
        std::vector<uint64_t> ptsList;
        assert(cap.start(
            1280, 720, 60, 4000,
            [&](const uint8_t*, size_t, bool, uint64_t pts90k) { ptsList.push_back(pts90k); },
            nullptr,
            "http://127.0.0.1:" + std::to_string(httpPort) + "/video.h264",
            [&](const std::string&, int, int, int) { readyCount.fetch_add(1); },
            [&](CaptureEndReason reason, const std::string&) {
                if (reason == CaptureEndReason::Eof) sawEof.store(true);
            }));
        for (int i = 0; i < 200 && cap.isRunning(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        chunkSrv.join();
        cap.stop();

        assert(readyCount.load() == 1);
        assert(sawEof.load());
        assert(ptsList.size() == 8);
        assert(ptsList[0] == 0 && ptsList[7] == 10500);
    }

    std::cout << "PSCordia core, IPC, audio relay, DAVE & capture regression tests passed!" << std::endl;
    return 0;
}
