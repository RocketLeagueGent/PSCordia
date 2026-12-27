#include "pscordia/platform/ps4_audio.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/platform/orbis_audio_in_abi.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#ifdef __PS4__
#include <orbis/AudioOut.h>
#include <orbis/libkernel.h>
#endif

namespace pscordia {

namespace {

#ifdef __PS4__
struct DynamicAudioApi {
    using AudioOutInitFn = int32_t (*)(void);
    using AudioOutOpenFn = int32_t (*)(int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t);
    using AudioOutSetVolFn = int32_t (*)(int32_t, int32_t, int32_t*);
    using AudioOutOutputFn = int32_t (*)(int32_t, const void*);
    using AudioOutCloseFn = int32_t (*)(int32_t);
    using AudioOutGetPortStateFn = int32_t (*)(int32_t, void*);

    using AudioInInitFn = int32_t (*)(void);
    using AudioInOpenFn = int32_t (*)(int32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using AudioInInputFn = int32_t (*)(int32_t, void*);
    using AudioInCloseFn = int32_t (*)(int32_t);

    AudioOutInitFn outInit = nullptr;
    AudioOutOpenFn outOpen = nullptr;
    AudioOutSetVolFn outSetVolume = nullptr;
    AudioOutOutputFn outOutput = nullptr;
    AudioOutCloseFn outClose = nullptr;
    AudioOutGetPortStateFn outGetPortState = nullptr;

    AudioInInitFn inInit = nullptr;
    AudioInOpenFn inOpen = nullptr;
    AudioInInputFn inInput = nullptr;
    AudioInCloseFn inClose = nullptr;

    bool loadedOut = false;
    bool loadedIn = false;

    void ensureLoaded() {
        if (!loadedOut) {
            int32_t outMod = static_cast<int32_t>(
                sceKernelLoadStartModule("/system/common/lib/libSceAudioOut.sprx", 0, nullptr, 0, nullptr, nullptr));
            if (outMod < 0) {
                outMod = static_cast<int32_t>(
                    sceKernelLoadStartModule("libSceAudioOut.sprx", 0, nullptr, 0, nullptr, nullptr));
            }
            if (outMod >= 0) {
                auto resolveOut = [&](const char* sym) -> void* {
                    void* p = nullptr;
                    sceKernelDlsym(outMod, sym, &p);
                    return p;
                };
                outInit = reinterpret_cast<AudioOutInitFn>(resolveOut("sceAudioOutInit"));
                outOpen = reinterpret_cast<AudioOutOpenFn>(resolveOut("sceAudioOutOpen"));
                outSetVolume = reinterpret_cast<AudioOutSetVolFn>(resolveOut("sceAudioOutSetVolume"));
                outOutput = reinterpret_cast<AudioOutOutputFn>(resolveOut("sceAudioOutOutput"));
                outClose = reinterpret_cast<AudioOutCloseFn>(resolveOut("sceAudioOutClose"));
                outGetPortState = reinterpret_cast<AudioOutGetPortStateFn>(resolveOut("sceAudioOutGetPortState"));
                loadedOut = (outInit && outOpen && outSetVolume && outOutput && outClose);
                PSC_LOG_INFO("AUD", std::string("libSceAudioOut.sprx mod=") + std::to_string(outMod) +
                             " resolved=" + (loadedOut ? "1" : "0"));
            } else {
                char buf[80];
                std::snprintf(buf, sizeof(buf), "libSceAudioOut.sprx load failed: 0x%08X", static_cast<unsigned>(outMod));
                PSC_LOG_WARN("AUD", buf);
            }
        }

        if (!loadedIn) {
            int32_t inMod = static_cast<int32_t>(
                sceKernelLoadStartModule("/system/common/lib/libSceAudioIn.sprx", 0, nullptr, 0, nullptr, nullptr));
            if (inMod < 0) {
                inMod = static_cast<int32_t>(
                    sceKernelLoadStartModule("libSceAudioIn.sprx", 0, nullptr, 0, nullptr, nullptr));
            }
            if (inMod >= 0) {
                auto resolveIn = [&](const char* sym) -> void* {
                    void* p = nullptr;
                    sceKernelDlsym(inMod, sym, &p);
                    return p;
                };
                inInit = reinterpret_cast<AudioInInitFn>(resolveIn("sceAudioInInit"));
                inOpen = reinterpret_cast<AudioInOpenFn>(resolveIn("sceAudioInOpen"));
                inInput = reinterpret_cast<AudioInInputFn>(resolveIn("sceAudioInInput"));
                inClose = reinterpret_cast<AudioInCloseFn>(resolveIn("sceAudioInClose"));
                loadedIn = (inInit && inOpen && inInput && inClose);
                PSC_LOG_INFO("AUD", std::string("libSceAudioIn.sprx mod=") + std::to_string(inMod) +
                             " resolved=" + (loadedIn ? "1" : "0"));
            } else {
                char buf[80];
                std::snprintf(buf, sizeof(buf), "libSceAudioIn.sprx load failed: 0x%08X", static_cast<unsigned>(inMod));
                PSC_LOG_WARN("AUD", buf);
            }
        }
    }
};

DynamicAudioApi gAudioApi;
#endif

}  // namespace

Ps4Audio::Ps4Audio()
    : micRing_(std::make_unique<SpscRingBuffer<int16_t, 16384>>()),
      playbackRing_(std::make_unique<SpscRingBuffer<int16_t, 32768>>()),
      streamPlaybackRing_(std::make_unique<SpscRingBuffer<int16_t, 32768>>()) {}

Ps4Audio::~Ps4Audio() {
    shutdown();
}

bool Ps4Audio::init(int32_t userId, const AudioConfig& cfg) {
    if (running_.load()) {
        return true;
    }

    userId_ = userId;
    setGainAndVolume(cfg.inputGain, cfg.outputVolume);
    muted_.store(cfg.startMuted, std::memory_order_relaxed);
    prevMicSample_ = 0;
    micDcPrevIn_ = 0.0f;
    micDcPrevOut_ = 0.0f;
    lastOutL_ = 0;
    lastOutR_ = 0;
    requestedPortType_.store(static_cast<int32_t>(cfg.outputPort), std::memory_order_relaxed);
    activePortType_.store(-1, std::memory_order_relaxed);
    activeUserId_.store(0, std::memory_order_relaxed);
    lastVolRc_.store(0, std::memory_order_relaxed);
    lastOutRc_.store(0, std::memory_order_relaxed);
    lastStateOutput_.store(0, std::memory_order_relaxed);
    lastStateChannels_.store(0, std::memory_order_relaxed);
    lastStateVolume_.store(0, std::memory_order_relaxed);
    lastPeak_.store(0, std::memory_order_relaxed);
    voiceGrainCount_.store(0, std::memory_order_relaxed);
    micRing_->clear();
    playbackRing_->clear();
    streamPlaybackRing_->clear();

#ifdef __PS4__
    gAudioApi.ensureLoaded();

    if (gAudioApi.loadedOut) {
        const int32_t outInitRc = gAudioApi.outInit();
        {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "sceAudioOutInit rc=0x%08X", static_cast<unsigned>(outInitRc));
            PSC_LOG_INFO("AUD", buf);
        }

        constexpr int32_t kSystemUserId = 0xFF;
        auto preferredUserForPort = [&](int32_t portType) -> int32_t {
            if (portType == static_cast<int32_t>(AudioOutPortPreference::Main) ||
                portType == static_cast<int32_t>(AudioOutPortPreference::Bgm) ||
                portType == static_cast<int32_t>(AudioOutPortPreference::Aux)) {
                return kSystemUserId;
            }
            return userId_;
        };
        auto alternateUserForPort = [&](int32_t portType) -> int32_t {
            const int32_t pref = preferredUserForPort(portType);
            return (pref == kSystemUserId) ? userId_ : kSystemUserId;
        };

        auto tryOpenAudioPort = [&](int32_t targetUserId, int32_t portType) -> bool {
            constexpr uint32_t kMixToMainAttr = 0x00020000u;
            uint32_t param = ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO;
            int32_t h = -1;
            if (portType == static_cast<int32_t>(AudioOutPortPreference::Personal)) {
                // Only PERSONAL supports MIX_TO_MAIN; non-Personal ports reject it on retail PS4.
                param = ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO | kMixToMainAttr;
                h = gAudioApi.outOpen(targetUserId, portType, 0, kHwGrainSamples, kSampleRate, param);
                if (h < 0) {
                    param = ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO;
                    h = gAudioApi.outOpen(targetUserId, portType, 0, kHwGrainSamples, kSampleRate, param);
                }
            } else {
                h = gAudioApi.outOpen(targetUserId, portType, 0, kHwGrainSamples, kSampleRate, param);
            }
            if (h < 0) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "sceAudioOutOpen(user=0x%X port=%d) failed: 0x%08X",
                              static_cast<unsigned>(targetUserId), portType, static_cast<unsigned>(h));
                PSC_LOG_WARN("AUD", buf);
                return false;
            }

            outHandle_ = h;
            activePortType_.store(portType, std::memory_order_relaxed);
            activeUserId_.store(targetUserId, std::memory_order_relaxed);
            int32_t vols[8] = { 32768, 32768, 32768, 32768, 32768, 32768, 32768, 32768 };
            const int32_t volRc = gAudioApi.outSetVolume(outHandle_, 0x3, vols);
            lastVolRc_.store(volRc, std::memory_order_relaxed);
            spkOpen_.store(true);

            uint16_t stateOutput = 0;
            uint8_t stateCh = 0;
            int16_t stateVol = 0;
            if (gAudioApi.outGetPortState) {
                struct PortStateRaw {
                    uint16_t output;
                    uint8_t channel;
                    uint8_t pad0;
                    int16_t volume;
                    uint16_t reroute;
                    uint64_t flag;
                    uint64_t reserved[2];
                } st {};
                if (gAudioApi.outGetPortState(outHandle_, &st) >= 0) {
                    stateOutput = st.output;
                    stateCh = st.channel;
                    stateVol = st.volume;
                }
            }
            lastStateOutput_.store(stateOutput, std::memory_order_relaxed);
            lastStateChannels_.store(stateCh, std::memory_order_relaxed);
            lastStateVolume_.store(stateVol, std::memory_order_relaxed);

            char buf[240];
            std::snprintf(
                buf,
                sizeof(buf),
                "libSceAudioOut opened (reqPort=%d port=%d handle=0x%08X user=0x%X param=0x%X volRc=0x%X stateOut=0x%X ch=%u stVol=%d)",
                requestedPortType_.load(std::memory_order_relaxed),
                portType,
                static_cast<unsigned>(outHandle_),
                static_cast<unsigned>(targetUserId),
                static_cast<unsigned>(param),
                static_cast<unsigned>(volRc),
                static_cast<unsigned>(stateOutput),
                static_cast<unsigned>(stateCh),
                static_cast<int>(stateVol));
            PSC_LOG_INFO("AUD", buf);
            return true;
        };

        struct PortCandidate {
            int32_t userId;
            int32_t portType;
            bool skip;
        };
        const int32_t cfgPort = static_cast<int32_t>(cfg.outputPort);
        const bool isPersonalReq = (cfgPort == static_cast<int32_t>(AudioOutPortPreference::Personal));
        const std::array<PortCandidate, 7> candidates {{
            { preferredUserForPort(cfgPort), cfgPort, false },
            { alternateUserForPort(cfgPort), cfgPort, isPersonalReq },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Aux), false },
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Personal), false },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main), false },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Bgm), false },
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Voice), false }
        }};

        for (size_t i = 0; i < candidates.size(); ++i) {
            if (candidates[i].skip) {
                continue;
            }
            bool duplicate = false;
            for (size_t j = 0; j < i; ++j) {
                if (candidates[j].skip) {
                    continue;
                }
                if (candidates[j].userId == candidates[i].userId &&
                    candidates[j].portType == candidates[i].portType) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) {
                continue;
            }
            if (tryOpenAudioPort(candidates[i].userId, candidates[i].portType)) {
                break;
            }
        }

        if (outHandle_ < 0) {
            PSC_LOG_WARN("AUD", "All sceAudioOutOpen attempts failed");
        }
    }

    if (gAudioApi.loadedIn) {
        const int32_t inInitRc = gAudioApi.inInit();
        {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "sceAudioInInit rc=0x%08X", static_cast<unsigned>(inInitRc));
            PSC_LOG_INFO("AUD", buf);
        }
        inSampleRate_ = 16000;
        inHandle_ = gAudioApi.inOpen(userId_, PS4_AUDIO_IN_PORT_TYPE_VOICE, 0, kHwGrainSamples, 16000, 0);
        if (inHandle_ < 0) {
            inSampleRate_ = kSampleRate;
            inHandle_ = gAudioApi.inOpen(userId_, 1u /* GENERAL */, 0, kHwGrainSamples, kSampleRate, 0);
        }
        if (inHandle_ >= 0) {
            micOpen_.store(true);
            char buf[96];
            std::snprintf(buf, sizeof(buf), "libSceAudioIn opened (%uHz mono, handle=%d)",
                          static_cast<unsigned>(inSampleRate_), inHandle_);
            PSC_LOG_INFO("AUD", buf);
        } else {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "sceAudioInOpen failed: 0x%08X", static_cast<unsigned>(inHandle_));
            PSC_LOG_WARN("AUD", buf);
        }
    }
#endif

    running_.store(true);
    const bool capStarted = captureThread_.start([this]() { captureLoop(); }, 256u * 1024u);
    const bool pbStarted = playbackThread_.start([this]() { playbackLoop(); }, 256u * 1024u);
    char threadBuf[96];
    std::snprintf(threadBuf, sizeof(threadBuf), "Audio threads started: capture=%d playback=%d",
                  capStarted ? 1 : 0, pbStarted ? 1 : 0);
    PSC_LOG_INFO("AUD", threadBuf);
    return capStarted || pbStarted;
}

void Ps4Audio::shutdown() {
    if (!running_.exchange(false)) {
        return;
    }

    if (captureThread_.joinable()) {
        captureThread_.join();
    }
    if (playbackThread_.joinable()) {
        playbackThread_.join();
    }

#ifdef __PS4__
    if (inHandle_ >= 0 && gAudioApi.inClose) {
        gAudioApi.inClose(inHandle_);
        inHandle_ = -1;
    }
    if (outHandle_ >= 0 && gAudioApi.outClose) {
        gAudioApi.outClose(outHandle_);
        outHandle_ = -1;
    }
#endif
    micOpen_.store(false);
    spkOpen_.store(false);
}

bool Ps4Audio::readMicFrame48kMono(int16_t* dst960) {
    if (!dst960) {
        return false;
    }
    constexpr size_t kMaxMicBacklog = static_cast<size_t>(kOpusFrameSamples) * 2u;
    const size_t avail = micRing_->availableRead();
    if (avail > kMaxMicBacklog) {
        micRing_->discard(avail - static_cast<size_t>(kOpusFrameSamples));
    }
    if (micRing_->availableRead() < static_cast<size_t>(kOpusFrameSamples)) {
        return false;
    }
    micRing_->pop(dst960, kOpusFrameSamples);
    return true;
}

bool Ps4Audio::writePlaybackFrame48kStereo(const int16_t* src960Stereo) {
    if (!src960Stereo) {
        return false;
    }
    constexpr size_t stereoSamples = static_cast<size_t>(kOpusFrameSamples) * 2;
    return playbackRing_->push(src960Stereo, stereoSamples) == stereoSamples;
}

bool Ps4Audio::writeStreamPlaybackFrame48kStereo(const int16_t* src960Stereo) {
    if (!src960Stereo) {
        return false;
    }
    constexpr size_t stereoSamples = static_cast<size_t>(kOpusFrameSamples) * 2;
    return streamPlaybackRing_->push(src960Stereo, stereoSamples) == stereoSamples;
}

void Ps4Audio::playTestTone() {
    // Trigger a pleasant ~240 ms two-note chime directly inside playbackLoop()
    testToneSamplesRemaining_.store(kSampleRate / 4, std::memory_order_release);
    PSC_LOG_INFO("AUD", "Triggered PS4 audio test chime: " + diagnosticStatus());
}

void Ps4Audio::setGainAndVolume(float inputGain, float outputVolume) {
    const float clampedGain = std::max(0.0f, std::min(4.0f, inputGain));
    const float clampedVol = std::max(0.0f, std::min(4.0f, outputVolume));
    inputGain_.store(clampedGain, std::memory_order_relaxed);
    outputVolume_.store(clampedVol, std::memory_order_relaxed);
}

std::string Ps4Audio::diagnosticStatus() const {
#ifdef __PS4__
    if (outHandle_ >= 0 && gAudioApi.outGetPortState) {
        struct PortStateRaw {
            uint16_t output;
            uint8_t channel;
            uint8_t pad0;
            int16_t volume;
            uint16_t reroute;
            uint64_t flag;
            uint64_t reserved[2];
        } st {};
        if (gAudioApi.outGetPortState(outHandle_, &st) >= 0) {
            lastStateOutput_.store(st.output, std::memory_order_relaxed);
            lastStateChannels_.store(st.channel, std::memory_order_relaxed);
            lastStateVolume_.store(st.volume, std::memory_order_relaxed);
        }
    }
    char buf[192];
    std::snprintf(
        buf,
        sizeof(buf),
        "req=%d act=%d h=0x%08X u=0x%X stOut=0x%X ch=%u stVol=%d outRc=0x%08X pk=%d g=%llu",
        requestedPortType_.load(std::memory_order_relaxed),
        activePortType_.load(std::memory_order_relaxed),
        static_cast<unsigned>(outHandle_),
        static_cast<unsigned>(activeUserId_.load(std::memory_order_relaxed)),
        static_cast<unsigned>(lastStateOutput_.load(std::memory_order_relaxed)),
        static_cast<unsigned>(lastStateChannels_.load(std::memory_order_relaxed)),
        static_cast<int>(lastStateVolume_.load(std::memory_order_relaxed)),
        static_cast<unsigned>(lastOutRc_.load(std::memory_order_relaxed)),
        lastPeak_.load(std::memory_order_relaxed),
        static_cast<unsigned long long>(voiceGrainCount_.load(std::memory_order_relaxed)));
    return std::string(buf);
#else
    return "host-stub";
#endif
}

void Ps4Audio::setMuted(bool muted) {
    muted_.store(muted, std::memory_order_relaxed);
    if (muted) {
        micRms_.store(0.0f, std::memory_order_relaxed);
    }
}

void Ps4Audio::captureLoop() {
    int16_t grain[kHwGrainSamples] {};

    while (running_.load(std::memory_order_relaxed)) {
#ifdef __PS4__
        if (inHandle_ >= 0 && gAudioApi.inInput) {
            const int32_t rc = gAudioApi.inInput(inHandle_, grain);
            if (rc < 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
        } else {
            std::memset(grain, 0, sizeof(grain));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#else
        std::memset(grain, 0, sizeof(grain));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif

        if (muted_.load(std::memory_order_relaxed)) {
            std::memset(grain, 0, sizeof(grain));
            micDcPrevIn_ = 0.0f;
            micDcPrevOut_ = 0.0f;
            micRms_.store(0.0f, std::memory_order_relaxed);
        } else {
            const float gain = inputGain_.load(std::memory_order_relaxed);
            double sumSq = 0.0;
            for (int i = 0; i < kHwGrainSamples; ++i) {
                const float x = static_cast<float>(grain[i]);
                const float y = x - micDcPrevIn_ + 0.995f * micDcPrevOut_;
                micDcPrevIn_ = x;
                micDcPrevOut_ = y;
                float s = std::max(-32768.0f, std::min(32767.0f, y * gain));
                grain[i] = static_cast<int16_t>(s);
                const float norm = s / 32768.0f;
                sumSq += static_cast<double>(norm) * static_cast<double>(norm);
            }
            const float rms = static_cast<float>(std::sqrt(sumSq / kHwGrainSamples));
            micRms_.store(rms, std::memory_order_relaxed);
        }

        if (inSampleRate_ == 16000) {
            int16_t up48k[kHwGrainSamples * 3];
            int32_t prev = prevMicSample_;
            for (int i = 0; i < kHwGrainSamples; ++i) {
                const int32_t cur = grain[i];
                up48k[i * 3 + 0] = static_cast<int16_t>((prev * 2 + cur) / 3);
                up48k[i * 3 + 1] = static_cast<int16_t>((prev + cur * 2) / 3);
                up48k[i * 3 + 2] = static_cast<int16_t>(cur);
                prev = cur;
            }
            prevMicSample_ = grain[kHwGrainSamples - 1];
            micRing_->push(up48k, static_cast<size_t>(kHwGrainSamples) * 3u);
        } else {
            micRing_->push(grain, kHwGrainSamples);
        }
    }
}

void Ps4Audio::playbackLoop() {
    alignas(64) int16_t grainBufs[2][kHwGrainSamples * 2] {};
    alignas(64) int16_t streamStereo[kHwGrainSamples * 2] {};
    int bufIdx = 0;

    uint64_t voiceGrains = 0;
    uint64_t emptyGrains = 0;
    int32_t lastOutRc = 0;
    uint32_t consecutiveOutErrs = 0;
    int32_t periodMaxPeak = 0;

    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "playbackLoop entered (outHandle=0x%08X)", static_cast<unsigned>(outHandle_));
        PSC_LOG_INFO("AUD", buf);
    }

    while (running_.load(std::memory_order_relaxed)) {
        int16_t* grainStereo = grainBufs[bufIdx];
        constexpr size_t stereoCount = static_cast<size_t>(kHwGrainSamples) * 2;
        constexpr size_t kMaxPlayBacklog = static_cast<size_t>(kOpusFrameSamples) * 2u * 3u;
        constexpr size_t kTargetPlayBacklog = static_cast<size_t>(kOpusFrameSamples) * 2u * 1u;
        const float outVol = outputVolume_.load(std::memory_order_relaxed);
        const size_t avail = playbackRing_->availableRead();
        if (avail > kMaxPlayBacklog) {
            playbackRing_->discard(avail - kTargetPlayBacklog);
        }

        const size_t streamAvail = streamPlaybackRing_->availableRead();
        if (streamAvail > kMaxPlayBacklog) {
            streamPlaybackRing_->discard(streamAvail - kTargetPlayBacklog);
        }

        bool hasVoice = false;
        if (playbackRing_->availableRead() >= stereoCount) {
            playbackRing_->pop(grainStereo, stereoCount);
            if (outVol != 1.0f) {
                for (size_t i = 0; i < stereoCount; ++i) {
                    float s = static_cast<float>(grainStereo[i]) * outVol;
                    grainStereo[i] = static_cast<int16_t>(std::max(-32768.0f, std::min(32767.0f, s)));
                }
            }
            hasVoice = true;
        } else {
            std::memset(grainStereo, 0, stereoCount * sizeof(int16_t));
        }

        bool hasStream = false;
        if (streamPlaybackRing_->availableRead() >= stereoCount) {
            streamPlaybackRing_->pop(streamStereo, stereoCount);
            for (size_t i = 0; i < stereoCount; ++i) {
                float ss = static_cast<float>(streamStereo[i]);
                if (outVol != 1.0f) {
                    ss *= outVol;
                }
                const int32_t mixed = static_cast<int32_t>(grainStereo[i]) + static_cast<int32_t>(ss);
                grainStereo[i] = static_cast<int16_t>(std::max<int32_t>(-32768, std::min<int32_t>(32767, mixed)));
            }
            hasStream = true;
        }

        if (hasVoice || hasStream) {
            lastOutL_ = grainStereo[stereoCount - 2];
            lastOutR_ = grainStereo[stereoCount - 1];
        } else {
            if (lastOutL_ != 0 || lastOutR_ != 0) {
                constexpr int kRampFrames = 32;
                const int rampFrames = std::min(kRampFrames, kHwGrainSamples);
                for (int i = 0; i < rampFrames; ++i) {
                    const float gain = static_cast<float>(rampFrames - 1 - i) / static_cast<float>(rampFrames);
                    grainStereo[i * 2 + 0] = static_cast<int16_t>(static_cast<float>(lastOutL_) * gain);
                    grainStereo[i * 2 + 1] = static_cast<int16_t>(static_cast<float>(lastOutR_) * gain);
                }
                if (rampFrames < kHwGrainSamples) {
                    std::memset(grainStereo + rampFrames * 2, 0,
                                static_cast<size_t>(kHwGrainSamples - rampFrames) * 2u * sizeof(int16_t));
                }
                lastOutL_ = 0;
                lastOutR_ = 0;
            } else {
                std::memset(grainStereo, 0, stereoCount * sizeof(int16_t));
            }
        }

        // Mix optional local test chime directly in playbackLoop (thread-safe, zero backlog truncation)
        int toneRem = testToneSamplesRemaining_.load(std::memory_order_acquire);
        if (toneRem > 0) {
            constexpr int kTotalTone = kSampleRate / 4;
            constexpr double kTwoPi = 6.283185307179586;
            if (toneRem == kTotalTone) {
                testToneSamplePos_ = 0;
            }
            const int take = std::min(toneRem, kHwGrainSamples);
            for (int i = 0; i < take; ++i, ++testToneSamplePos_) {
                const double freq = (testToneSamplePos_ < (kTotalTone / 2)) ? 587.33 : 880.0;
                double env = 1.0;
                if (testToneSamplePos_ < 480) {
                    env = static_cast<double>(testToneSamplePos_) / 480.0;
                } else if (testToneSamplePos_ > kTotalTone - 1440) {
                    env = static_cast<double>(kTotalTone - testToneSamplePos_) / 1440.0;
                }
                const double s = std::sin(kTwoPi * freq * static_cast<double>(testToneSamplePos_) / static_cast<double>(kSampleRate));
                const int32_t tonePcm = static_cast<int32_t>(s * env * 9500.0);
                const int32_t l = std::max<int32_t>(-32768, std::min<int32_t>(32767, static_cast<int32_t>(grainStereo[i * 2 + 0]) + tonePcm));
                const int32_t r = std::max<int32_t>(-32768, std::min<int32_t>(32767, static_cast<int32_t>(grainStereo[i * 2 + 1]) + tonePcm));
                grainStereo[i * 2 + 0] = static_cast<int16_t>(l);
                grainStereo[i * 2 + 1] = static_cast<int16_t>(r);
            }
            testToneSamplesRemaining_.fetch_sub(take, std::memory_order_release);
        }

#ifdef __PS4__
        int32_t grainPeak = 0;
        for (size_t i = 0; i < kHwGrainSamples * 2; ++i) {
            const int32_t s = grainStereo[i];
            const int32_t a = s < 0 ? -s : s;
            if (a > grainPeak) {
                grainPeak = a;
            }
        }
        if (grainPeak > periodMaxPeak) {
            periodMaxPeak = grainPeak;
        }
        if (grainPeak > 0) {
            ++voiceGrains;
        } else {
            ++emptyGrains;
        }

        if (outHandle_ >= 0 && gAudioApi.outOutput) {
            const int32_t outRc = gAudioApi.outOutput(outHandle_, grainStereo);
            bufIdx ^= 1;
            lastOutRc_.store(outRc, std::memory_order_relaxed);
            voiceGrainCount_.store(voiceGrains, std::memory_order_relaxed);
            if (grainPeak > 0) {
                lastPeak_.store(grainPeak, std::memory_order_relaxed);
            }
            if (outRc < 0) {
                ++consecutiveOutErrs;
            } else {
                consecutiveOutErrs = 0;
            }

            const bool firstNonZero = (grainPeak > 0 && voiceGrains == 1);
            const bool periodic = (voiceGrains > 0 && (voiceGrains % 1000ULL) == 0ULL && grainPeak > 0);
            const bool newErr = (outRc < 0 && outRc != lastOutRc);
            if (firstNonZero || periodic || newErr) {
                char buf[160];
                std::snprintf(
                    buf,
                    sizeof(buf),
                    "playback stats: handle=0x%08X voice=%llu empty=%llu peak=%d outRc=0x%08X",
                    static_cast<unsigned>(outHandle_),
                    static_cast<unsigned long long>(voiceGrains),
                    static_cast<unsigned long long>(emptyGrains),
                    periodMaxPeak,
                    static_cast<unsigned>(outRc));
                PSC_LOG_INFO("AUD", buf);
                periodMaxPeak = 0;
            }
            lastOutRc = outRc;
            if (outRc < 0 && consecutiveOutErrs >= 10u) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif
    }
}

}  // namespace pscordia
