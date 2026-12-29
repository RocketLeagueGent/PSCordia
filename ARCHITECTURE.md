# Architecture — PSCordia

Date: 2026-12-29
Baseline: commit `6bcb404`

## 1. System overview

PSCordia is a native PS4 application split into two executables:

- **Daemon** (`pscordiad`, title `PSCD00002`): background `gdd` daemon. Keeps Discord gateway/voice/stream state and PS4 audio alive while a retail game is running.
- **UI** (`pscordia_ui`, title `PSCD00001`): foreground SDL2 application that renders the interface and decodes watched video.

They communicate over loopback TCP.

```text
+---------------------------- PSCD00002 daemon ----------------------------+
| AppConfig / config.json                                                   |
| RestClient (libcurl + mbedtls)                                           |
| GatewayClient (WSS gateway v10, presence)                                |
| VoiceEngine (voice gateway v8, UDP RTP, AEAD, DAVE, libopus)             |
| StreamEngine (stream signaling, RTP/RTCP, DAVE, capture orchestration)   |
| DaveSession (libdave + mlspp + OpenSSL, optional build flag)             |
| Ps4Audio (dynamic libSceAudioIn / libSceAudioOut)                        |
| Ps4GameTracker (foreground title + Rich Presence)                        |
| Ps4VideoCapture (libSceAvcap / HTTP Annex-B / MPEG-TS fallback)          |
| IpcServer 127.0.0.1:41907 (NDJSON)                                       |
| VideoFrameServer 127.0.0.1:41908 (YUV420 frames)                         |
+-------------------------------+------------------------------------------+
                                | loopback TCP
+-------------------------------v------------------------------------------+
| PSCD00001 UI                                                             |
| IpcClient (commands/events)                                              |
| AppUi (Classic / Stage / Spotlight), Ps4Pad, Ps4Ime                     |
| VideoDecoderClient (FFmpeg) + VideoFrameClient                           |
| AvatarCache, ChatImageCache, Ps4System bootstrap                         |
+--------------------------------------------------------------------------+
```

## 2. Entry points

- Daemon entry: `src/daemon/daemon_main.cpp`.
  - Initializes constrained daemon environment, heap wrapping, config, logger, platform helpers.
  - Constructs the runtime from `src/daemon/daemon_runtime.cpp`.
- UI entry: `src/ui/ui_main.cpp`.
  - Initializes SDL2/PS4 system services, loads config, starts `AppUi`, connects `IpcClient`.

## 3. Core modules

### 3.1 Configuration

- Model: `include/pscordia/core/config.hpp`.
- Load/save: `src/core/config.cpp`.
- Default path: `/data/pscordia/config.json` (see README/design).
- `StreamConfig` currently contains:
  - `StreamQualityPreset quality` default `Balanced720p60`.
  - `std::string externalSourceUrl`.
- Presets:
  - `Balanced720p60` = 1280×720 @ 60 fps, 4500 kbps (default).
  - `LowBandwidth720p60` = 1280×720 @ 60 fps, 2500 kbps.
  - `Smooth540p60` = 540p @ 60 fps.
  - `Pro1080p60` = 1920×1080 @ 60 fps, 6000 kbps, with base-console fallback note.

### 3.2 Discord REST and Gateway

- `RestClient`, `GatewayClient`, `TlsWebSocket`, `CurlTls`, `AuthProfile`, `RemoteAuth`.
- Gateway opcodes/codes are handled in `src/discord/gateway_client.cpp`.
- Stream-specific gateway events feed `StreamEngine`: `STREAM_CREATE`, `STREAM_SERVER_UPDATE`, `STREAM_DELETE`.

### 3.3 Voice

- `VoiceEngine` manages voice channel connection, UDP transport, encryption, per-user volume/mute, and opus audio.
- `DaveSession` provides DAVE/E2EE when built with `PSCORDIA_ENABLE_DAVE=ON`.

### 3.4 Stream / Go Live

`StreamEngine` is the integration point between:

- gateway stream signaling,
- voice/stream WebSocket endpoint,
- UDP/RTP media,
- DAVE,
- `Ps4VideoCapture`,
- `VideoFrameServer` (watch path).

Existing broadcast flow, source-verified:

1. UI sends `start_go_live`.
2. `daemon_runtime.cpp` validates the target stream and calls `StreamEngine::beginBroadcast`.
3. `beginBroadcast` records stream metadata and calls `resolveStreamQualityParams(config_.stream.quality, ...)`.
4. Gateway event handling creates/updates the stream session (`onStreamCreate`, `onStreamServerUpdate`).
5. Once session data is ready, `StreamEngine` connects to the stream voice endpoint (`wss://<endpoint>/?v=8`), performs select protocol, negotiates encryption/DAVE.
6. In broadcasting mode it calls `Ps4VideoCapture::start(...)` with the resolved width/height/fps/bitrate and external source URL.
7. Capture callbacks deliver normalized H.264 access units (with SPS/PPS and IDR awareness) into `StreamEngine`.
8. `StreamEngine` packetizes into RTP (RFC 6184 FU-A/STAP-A), encrypts according to negotiated mode, sends RTX/receiver reports/keyframe requests as needed, and marks active only after the media path is ready.
9. `stop_stream` tears down capture, threads, sockets, DAVE state and reports status.

Watch flow, source-verified:

1. UI sends `watch_stream`.
2. Daemon calls `StreamEngine::beginWatch`.
3. Stream RTP video is received/decrypted/validated and forwarded to `VideoFrameServer`.
4. UI `VideoDecoderClient` decodes H.264/VP8 via FFmpeg and renders it.

### 3.5 Capture subsystem

File: `src/platform/ps4_video_capture.cpp` / `include/pscordia/platform/ps4_video_capture.hpp`.

Backends, in order:

1. Custom `mpegts://host:port` source.
2. Custom `http://` or `https://` Annex-B H.264 source.
3. Native `libSceAvcap` backend.

Native details verified in source:

- Loads `libSceAvcap`/`libSceAvcap2` from candidate paths, resolving `sceVshAvcapInit`, `Term`, `OpenVideoEx`, `Start`, `Stop`, `Close`, `GetInfo`, `ReadVideo`, `SetInfo`.
- Opens capture with a 66-word (`0x108`-byte) request buffer.
- Profile mapping: height <=360 → 17, <=540 → 18, <=720 → 19, else 20.
- Request uses fixed `f = 60` fps in source.
- Error codes decoded:
  - `0x80a70001` invalid parameter/state,
  - `0x80a70004` encoder reset,
  - `0x80a70008` busy (retried up to a 1500 ms deadline on open),
  - `0x80a70009` interrupted,
  - `0x80a7000a` explicitly unconfirmed.
- Requires a valid handle from `OpenVideoEx`; downstream failures are surfaced via capture error callbacks.
- PTS handling:
  - Avcap path computes `pts90k` from elapsed milliseconds, then if non-increasing forces `prev + 450` (5 ms at 90 kHz), regardless of configured fps.
  - HTTP fallback uses `90000 / max(15, fps)`.
  - MPEG-TS fallback parses PES PTS markers.
- Access-unit normalization caches SPS/PPS and detects IDR.

### 3.6 Audio

- `src/platform/ps4_audio.cpp` dynamically loads `libSceAudioOut.sprx` / `libSceAudioIn.sprx`.
- Audio ports include Voice/BGM/Main/Personal/Aux preferences in config.
- Voice call audio uses opus 48 kHz / 20 ms frames.
- No verified gameplay-audio capture/mux path for Go Live broadcasting was found in the inspected source.

### 3.7 IPC

- `src/ipc/ipc_server.cpp`, `src/ipc/ipc_protocol.cpp`, `src/ipc/ipc_client.cpp`.
- NDJSON messages with `cmd` / `event` fields.
- Commands include configuration, messages, voice, streams, logs, shutdown.
- Stream commands: `watch_stream`, `start_go_live`, `stop_stream`.
- Stream events: `stream_status`, `active_streams`.

### 3.8 UI

- `src/ui/app_ui.cpp`, `include/pscordia/ui/app_ui.hpp`.
- Quality display labels currently advertise 60 fps for all presets, e.g. `"720p 60fps (4.5 Mbps)"`.
- Go Live controls exist; their truthfulness depends on backend status events.

## 4. Dependency direction

```text
UI
 └─ IpcClient ──► IpcServer
                    └─ DaemonRuntime
                         ├─ AppConfig
                         ├─ GatewayClient ──► Discord gateway
                         ├─ RestClient ─────► Discord REST
                         ├─ VoiceEngine ────► voice gateway / UDP / DAVE / opus
                         └─ StreamEngine
                              ├─ GatewayClient events
                              ├─ DaveSession (optional)
                              ├─ Ps4VideoCapture
                              │    └─ libSceAvcap / HTTP / MPEG-TS
                              └─ VideoFrameServer ──► UI VideoDecoderClient
```

## 5. Build targets and dependencies

From `CMakeLists.txt`:

- Shared: `config.cpp`, `logger.cpp`, `models.cpp`, `ipc_protocol.cpp`.
- Runtime: daemon runtime, PS4 notifier/video capture/game tracker/random, Discord auth/curl/tls/rest/gateway, voice dave/voice/stream, IPC server/bridges.
- Daemon: `ps4_audio`, `ps4_daemon_system`, `daemon_main`.
- UI: SDL2/FFmpeg/libpng/etc.
- Options:
  - `PSCORDIA_ENABLE_DAVE=OFF` by default.
  - `PSCORDIA_BUILD_TESTS=OFF` by default.
- PS4 CI uses Docker + OpenOrbis; local host currently has CMake 4.4.3 but no Docker/WSL.

## 6. Requested target vs current architecture

The target pipeline is:

`PS4 gameplay → capture → processing → H.264 encode → Discord Go Live`.

Current architecture already has:

- Stream signaling/media transport (`StreamEngine`).
- H.264 packetization and encryption gating.
- A native capture probe path (`libSceAvcap`).
- UI/IPC controls.

Architecture-level work still needed for the target:

1. Make 720p @ 30 fps an explicit, verified path (config, UI, capture, PTS, encoder/capture request).
2. Isolate firmware-sensitive capture behavior and gate it on 14.05 evidence rather than 60 fps assumptions.
3. Add an explicit implementation/verification boundary for capture failures (especially `0x80a7000a`).
4. Define gameplay audio capture and synchronization, or explicitly keep it out until feasible.
5. Validate Discord session signaling and media transport against live Discord behavior.
