# Progress — PSCordia Go Live / 720p30 Work

Date: 2026-12-29
Repository root: `C:\Users\KRITIKOSAngelos\PSCordia` (baseline `6bcb404`, no commits made)

| Milestone | Status | Evidence / gap |
|---|---|---|
| 1. Repository + REA analysis | Complete (source-level) | `REVERSE_ENGINEERING.md`, `ARCHITECTURE.md`. REA tools discovered and `reverse-engineer-anything` skill loaded; no REA artifact call was run because the skill directs source repositories to normal repo tools. |
| 2. Firmware 14.05 + capture research | Partial | `FIRMWARE_COMPATIBILITY.md`, `CAPTURE_IMPLEMENTATION.md`. GoldHEN FTP/BinLoader/KLog and system libs confirmed on `192.168.0.50`; FW 14.05 not independently confirmed (conflicting historical 14.02 log line); Avcap 30fps behavior unverified. |
| 3. Capture proof of concept | Not done on hardware | Existing `libSceAvcap` backend and HTTP/MPEG-TS fallbacks inspected; Avcap request now fps-aware and default path resolves 720p30. No binary built/run on PS4, no frames acquired or validated. |
| 4. Encoding | Not done in this repo | Broadcasting takes pre-encoded Annex-B H.264 from capture backends; there is no software H.264 encoder module. Avcap may use VCE hardware indirectly, unverified on target. No decoder/validated H.264 output from this work. |
| 5. Discord protocol implementation | Code exists, unverified live | `DISCORD_STREAMING.md` documents stream Gateway op 18/19/20/22, stream WS op 1/2/4/12/DAVE, UDP discovery, AEAD RTP, RFC 6184. No live Discord session run; server acceptance and Go Live visibility unknown. |
| 6. Backend integration | Partially pre-existing + wired | `start_go_live`/`stop_stream` resolve stream quality and stop capture on failure; `StreamEngine` gates video-active on capture Ready. Host compile not completed. |
| 7. Frontend integration | Code updated, unverified | 5-preset cycle with `720p 30fps (4.5 Mbps)` default; status labels use existing status. No UI build or run. |
| 8. End-to-end testing | Not started | See `TESTING.md`; no host tests or console tests executed. |
| 9. Optimization / release | Not started | No profiling; no package built. |

## Changes made this session (all uncommitted)

- Added `Balanced720p30` (1280×720, 30 fps, 4500 kbps) as default stream preset in config, UI default, UI cycle, UI label, example config and tests; kept all four existing 60 fps presets.
- Made `buildAvcapVideoRequest` fps-aware; Avcap open/log/ready/PTS use `activeFps` instead of hard-coded 60/450.
- Resolved default cap values to 30 fps in `StreamEngine` while continuing to resolve `config.stream.quality` before start.
- Created `REVERSE_ENGINEERING.md`, `ARCHITECTURE.md`, `FIRMWARE_COMPATIBILITY.md`, `CAPTURE_IMPLEMENTATION.md`, `DISCORD_STREAMING.md`, `BUILDING.md`, `TESTING.md`, `PROGRESS.md`.

## Open blockers / required next actions

1. **Verify FW 14.05** from console System Information and record it. Current console evidence only shows historical 14.02 in `/data/UnityOrbisBridge.log` and build#1286638 in vshlog.
2. **Build** on Linux/WSL with dependencies (tests) or Docker with OpenOrbis (PS4 PKG/ELF). Local Windows toolchain lacks nlohmann_json/pkg-config libs and Docker.
3. **Run host tests** (`ctest`) and record results; especially new config assertions.
4. **On-console test**: install daemon, connect voice with user account, start Go Live, inspect KLog for Avcap 30fps acceptance and IDR readiness, verify a second Discord client sees real gameplay, test 10+ minute stability, stop/restart, Wi-Fi interruption.
5. **Audio**: gameplay audio capture/mux for broadcast remains unimplemented; only video is published. If audio is required, investigate PS4 audio capture interfaces separately without disrupting gameplay.
6. **Protocol drift**: confirm current Discord streaming ops/fields and DAVE behavior; keep stream protocol code isolated in `src/voice/stream_engine.cpp` if updates are needed.
7. **Performance**: no CPU/memory/latency measurements exist; capture path relies on Avcap VCE rather than a C++ scaler/encoder.

## Known limits

- No claim that Go Live works on this PS4, on FW 14.05, or on current Discord servers.
- No claim that VCE hardware encoding is active or that `fps=30` in profiles 17–20 is accepted by `libSceAvcap`.
- No frame format conversion/scaling code in the broadcast path; it is inside the backend/pre-encoded stream.
- No commit/push was made; changes are local working tree edits.
