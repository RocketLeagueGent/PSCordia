# Testing PSCordia (including 720p30 changes)

Date: 2026-12-29

This records the available tests, what the 720p30 change touched, and what was actually executed. Nothing was run successfully in this session.

## 1. Test inventory

- `tests/test_core.cpp` — host `pscordia_tests` executable. Covers config parsing/round-trip, stream quality preset strings/params, models, IPC helpers, media/codec helpers, capture request/fallback logic that compiles on host, and other core behavior. No other test files exist in the repository.
- Ctest entry: `pscordia_core_tests` (`CMakeLists.txt` `add_test`).
- CI: `.github/workflows/build-ps4.yml` runs the tests with ASan/UBSan and TSan on Ubuntu.
- On-console testing: no automated PS4 harness is in the repo. Existing real-hardware statements in README are upstream release claims, not tests executed here.

## 2. 720p30 expectations added/updated

`tests/test_core.cpp` now asserts:

- `streamQualityToString(Balanced720p30) == "720p30"`.
- `parseStreamQuality("720p30") == Balanced720p30`.
- All previous presets still map exactly: `720p60`, `720p60_low`, `540p60`, `1080p60`.
- Unknown values fall back to `Balanced720p30`.
- `resolveStreamQualityParams(Pro1080p60) == 1920x1080@60, 6000 kbps`; `Smooth540p60 == 960x540@60, 2000 kbps`; `Balanced720p30 == 1280x720@30, 4500 kbps`; `Balanced720p60 == 1280x720@60, 4500 kbps`.
- Config save/load round-trip preserves `Balanced720p30` and empty `externalSourceUrl`; a legacy config without a `stream.quality` field resolves to `Balanced720p30`.

Any new test assertions beyond these require an actual run to be trusted.

## 3. Commands to run

On a Linux host (or WSL) with the dependencies in `BUILDING.md`:

```bash
cmake -B build-host-tests -G Ninja -DCMAKE_BUILD_TYPE=Debug -DPSCORDIA_BUILD_TESTS=ON
cmake --build build-host-tests -j"$(nproc)"
ctest --test-dir build-host-tests --output-on-failure
```

Sanitizers:

```bash
cmake -B build-host-tests -G Ninja -DCMAKE_BUILD_TYPE=Debug -DPSCORDIA_BUILD_TESTS=ON \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -Werror=return-type"
cmake --build build-host-tests -j"$(nproc)"
ctest --test-dir build-host-tests --output-on-failure
```

## 4. Test matrix still required

### Host (no PS4 hardware)

| Area | Test | Status |
|---|---|---|
| Config | 720p30 string/parse/params/default/round-trip (above) | Not executed; code assertions added |
| Capture request builder | Build Avcap request for fps=30/60; check fields and PTS floor arithmetic | Not executed; request builder is compiled into host tests via `ps4_video_capture.cpp` |
| HTTP/MPEG-TS fallback | Feed Annex-B/TS fixtures, verify IDR gating and PTS step 90000/fps | Not executed; no new fixtures added |
| Encoder | N/A in PSCordia — broadcasting consumes an already-encoded Annex-B H.264 stream; there is no software encoder module in this repo |
| Stream engine | RTP FU-A/STAP-A packetisation, AEAD round-trip, DAVE gating, handshake state machine | Not executed |
| IPC/config | `start_go_live`/`stop_stream` daemon paths | Not executed |

### On-target PS4 (CUH-1216A, FW 14.05, GoldHEN)

| Check | How | Status |
|---|---|---|
| Firmware is 14.05 | Console Settings → System → System Information | Not verified (see `FIRMWARE_COMPATIBILITY.md`) |
| Avcap init/open accepts 720p30 | Load built daemon, start Go Live to Discard/print, read KLog/daemon logs for `libSceAvcap` rc codes and `ready backend=avcap 1280x720@30` | Not run |
| Captured image is real gameplay | Start a game, broadcast, confirm motion follows controller | Not run |
| H.264 output decodable | Decode received stream locally (e.g. `ffprobe`/`ffplay` on an RTP capture or Wireshark export) | Not run |
| CPU/memory/frame rate over 10+ minutes | Daemon logs/time stats and visual smoothness | Not run |
| Discord Go Live visible | Second Discord user opens the stream in the voice channel | Not run |
| Stop/restart and network interruption | Stop stream, confirm active=false/delete; toggle Wi-Fi/disconnect and reconnect | Not run |
| Audio | None implemented for broadcast; confirm video-only stream behavior | Not implemented |
| Internet preserved | Discord voice + gateway online while daemon runs | Not exercised for streaming |

## 5. Actual execution record for this session

- No host tests were built or run. Local attempt to syntax-check `src/core/config.cpp` with MSVC failed at the missing `nlohmann/json.hpp`; pkg-config dependencies are absent. No ctest output exists.
- No PS4 binary was built, installed, or run. Console probes were read-only FTP/port checks and are documented in `FIRMWARE_COMPATIBILITY.md`; they are not capture/stream tests.
- No Discord account or voice channel was used; no Go Live session was created.

Therefore every claim about runtime behavior of the 720p30 path remains a hypothesis grounded in source inspection, not an observed test result.
