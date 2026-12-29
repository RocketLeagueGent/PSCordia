# Reverse Engineering Report — PSCordia

Date: 2026-12-29
Repository: `https://github.com/sedsujim/PSCordia`
Inspected commit: `6bcb404` (`Merge pull request #14 from sedsujim/feat/go-live-hardware-capture`)

## 1. Scope and method

This report records what was established from the repository itself, separately from claims that still require PS4 hardware or external protocol verification.

Evidence used:

- Local clone at `C:\Users\KRITIKOSAngelos\PSCordia`.
- Source, headers, build files, scripts, tests, README and `docs/DESIGN.md`.
- No PS4 console, GoldHEN runtime, Discord test account, or on-target build was available in this session.
- No source changes, commits, or pushes were made during this analysis pass.

### REA MCP and skills — actual usage

- Discovered the connected `rea` namespace and its `tools.rea.*` inventory through OpenCode `search`.
- Loaded the `reverse-engineer-anything` skill and read its instructions.
- That skill's own rule: for ordinary analysis of a complete source repository, use normal repository tools and do not run REA readiness/provider commands.
- Actual REA artifact analysis calls executed: **none**. No `tools.rea.*` tool was invoked, no binary/provider session was opened, and no `rea doctor` was run.
- Reason: PSCordia is a source repository; the questions answered here come from source and build files, not from a shipped binary or runtime capture.
- This limitation is explicit: REA was discovered and its skill read, but no REA evidence is claimed.

## 2. Verified repository facts

| Area | Verified fact | Evidence |
|---|---|---|
| Product | Native C/C++17 Discord client for jailbroken PS4 / GoldHEN | `README.md`, `CMakeLists.txt` |
| Process split | Background `pscordiad` under `PSCD00002`; foreground SDL2 UI `PSCD00001` | `docs/DESIGN.md`, `CMakeLists.txt` |
| UI/daemon IPC | Loopback TCP NDJSON on `127.0.0.1:41907` | `docs/DESIGN.md`, `src/ipc/ipc_server.cpp` |
| Watch video transport | Loopback video frame server on `127.0.0.1:41908` (YUV420 to UI decoder) | `docs/DESIGN.md`, `src/ipc/video_frame_bridge.cpp` |
| Daemon constraint | `gdd` daemon; heap capped at 12 MB; audio modules loaded dynamically | `docs/DESIGN.md`, `src/daemon/daemon_main.cpp`, `src/platform/ps4_audio.cpp` |
| Streaming | `StreamEngine` implements Discord stream signaling + RTP/RTCP + DAVE handling | `src/voice/stream_engine.cpp` |
| Capture | `Ps4VideoCapture` implements native `libSceAvcap` backend plus HTTP Annex-B and MPEG-TS fallbacks | `src/platform/ps4_video_capture.cpp` |
| Config | `AppConfig` has a `StreamConfig`; presets are currently 60 fps (`720p60`, `720p60_low`, `540p60`, `1080p60`) | `include/pscordia/core/config.hpp`, `src/core/config.cpp` |
| Host tests | `tests/test_core.cpp` contains configuration, IPC, stream packetization/state tests | `tests/test_core.cpp` |
| Build | CMake; Docker/OpenOrbis script for PS4 PKG; host demo target; CI workflow runs host tests and Docker PS4 build | `CMakeLists.txt`, `scripts/`, `.github/workflows/build-ps4.yml` |

## 3. Existing Go Live implementation — what is actually present

The repository already contains substantial Go Live plumbing; it is not a blank feature:

1. UI exposes Go Live/watch controls and quality selector.
2. IPC has `watch_stream`, `start_go_live`, and `stop_stream`.
3. `daemon_runtime.cpp` resolves the selected stream/channel and calls `StreamEngine::beginWatch` or `StreamEngine::beginBroadcast`.
4. `GatewayClient` handles stream-related gateway events (`STREAM_CREATE`, `STREAM_SERVER_UPDATE`, `STREAM_DELETE`).
5. `StreamEngine`:
   - connects to the voice/stream gateway (`wss://.../?v=8`),
   - selects H.264/VP8 plus encryption mode,
   - parses stream session descriptions,
   - initializes DAVE where negotiated,
   - has RTP/RTCP, RTX/SR, keyframe refresh, FU-A/STAP-A handling,
   - gates encrypted video TX on DAVE readiness,
   - supports watch receive/decode paths.
6. `Ps4VideoCapture` attempts hardware capture through `libSceAvcap` exports (`sceVshAvcapInit`, `OpenVideoEx`, `Start`, `Stop`, `Close`, `GetInfo`, `ReadVideo`, `SetInfo`), with:
   - profiles 17–20 mapped to 360/540/720/1080p at 60 fps,
   - SPS/PPS caching and access-unit normalization,
   - timeout/retry handling for `EBUSY`, `ERESET`, `EINTR`,
   - HTTP Annex-B H.264 and `mpegts://` source fallbacks.

## 4. Verified gaps and risks against the requested target

| Target requirement | Repository state | Status |
|---|---|---|
| Target firmware 14.05 verified | No runtime verification in this session; README badge advertises 9.00–12.52+ | **Unverified** |
| GoldHEN compatibility on 14.05 | Not tested here | **Unverified** |
| Actual PS4 gameplay capture | Native Avcap backend exists, but no evidence of successful capture on 14.05; error `0x80a7000a` is explicitly labeled unconfirmed | **Unverified on target** |
| 720p30 initial stream | Config/UI/defaults are 60 fps; `Ps4VideoCapture` clamps fps to 15–60 but Avcap request uses fixed 60 fps profiles | **Mismatch** |
| H.264 output | HTTP/Annex-B and MPEG-TS backends emit H.264 access units; native Avcap path expects hardware H.264 | **Partially verified by source; not on target** |
| Discord Go Live publish | Signaling/RTP/DAVE code exists but no live Discord session was tested | **Unverified at runtime** |
| Game audio capture | `Ps4Audio` handles voice audio I/O; a gameplay audio capture/encode/mux path for Go Live is not established | **Missing / unverified** |
| Frontend reflects real state | UI has stream status wiring; correctness depends on backend and hardware | **Source-level present; runtime unverified** |
| `config.example.json` documents stream settings | File has no `stream` section | **Documentation gap** |

## 5. Firmware-specific surface found in source

- No firmware kernel offset table was found in the inspected streaming/capture path.
- Capture is the main firmware-sensitive area: it loads `libSceAvcap` / `libSceAvcap2`, resolves `sceVshAvcap*` symbols dynamically, and uses fixed request layouts/profile IDs.
- Dynamic symbol resolution reduces hard-coded address dependence, but it does not prove those exports, profiles, or permissions work on firmware 14.05.
- GoldHEN version, 14.05 syscall availability, sandbox permissions for loading `libSceAvcap`, and Discord network policy still require on-console evidence.

## 6. Findings ledger

| ID | Finding | Evidence type | Confidence |
|---|---|---|---|
| F1 | Dual-process PS4 architecture with loopback IPC/video channels | Source + README/design docs | High |
| F2 | Go Live commands/events are wired through UI → IPC → daemon → StreamEngine | Source | High |
| F3 | StreamEngine contains real signaling/media/DAVE code paths, not a UI mock | Source | High |
| F4 | Native capture depends on dynamic `sceVshAvcap*` exports and fixed 60 fps profiles | Source | High |
| F5 | `0x80a7000a` cause and behavior on 14.05 are unresolved in the repo | Source comment/log text | High |
| F6 | Audio path for broadcasting gameplay is not demonstrated | Source absence | Medium — could exist outside inspected files |
| F7 | Firmware 14.05 and GoldHEN runtime behavior cannot be claimed from source | Absence of hardware | High |

## 7. Open questions

1. Does `libSceAvcap` load and expose the expected exports under GoldHEN on firmware 14.05?
2. Which capture profile/request values produce valid H.264 on 14.05, and what does `0x80a7000a` actually mean there?
3. Is 30 fps selectable at the Avcap layer, or must capture run at 60 fps and be downsampled/transcoded to 30 fps?
4. Does a real Discord stream session accept this client's signaling/DAVE/RTP behavior on the current Discord service?
5. Can PS4 gameplay audio be captured without disrupting the game, and how would it be synchronized and encoded?
