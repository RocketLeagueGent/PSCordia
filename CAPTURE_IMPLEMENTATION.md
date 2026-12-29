# Capture Implementation — PSCordia

Date: 2026-12-29
Scope: what the capture subsystem in `src/platform/ps4_video_capture.cpp` actually does, what changed for the 720p30 target, and what remains unverified.

## 1. Pipeline

```text
Ps4VideoCapture::start(w,h,fps,bitrateKbps, callbacks..., externalSourceUrl)
  -> worker thread: captureLoop()
       backend 1: libSceAvcap  (VCE hardware, 60 fps RemotePlay profile IDs)
       backend 2: HTTP Annex-B H.264 stream (externalSourceUrl)
       backend 3: MPEG-TS H.264 on 127.0.0.1:5900
  -> normalised access units (Annex-B, SPS/PPS cache, IDR gating)
  -> H264FrameCallback(annexB, len, isKeyframe, pts90k)
  -> StreamEngine::publishEncodedH264()  (DAVE-gated RTP packetisation)
```

- `start()` clamps `fps` to 15–60, bitrate to 1000–15000 kbps, defaults 1280×720.
- The capture class knows nothing about Discord; the stream engine knows nothing about Avcap. The seam is the Annex-B callback plus `CaptureReadyCallback(backend, w, h, fps)` and `CaptureEndedCallback(reason, detail)`.

## 2. Backends

1. **libSceAvcap** (`runAvcapBackend`)
   - Dynamically resolves `sceVshAvcapInit/Term/Open/Start/Stop/Close/ReadVideo/GetInfo/SetInfo` from `libSceAvcap.sprx`.
   - Builds the 66-word request (`0x108` bytes) in `buildAvcapVideoRequest`:
     - `req[0x04/4] = 0` (RemotePlay usage), `0x08/0x0c = profile`, `0x10/0x14 = bitrate` (kbps and bps), `0x1c/0x54 = fps`, `0x34/0x48 = bitrate/8/fps`, `0x50 = bitrate/fps`, `0x4c = 20` for 1080p else `25`.
   - Profile IDs by height: ≤360→17, ≤540→18, ≤720→19, else 20.
   - Open retries on `0x80a70008` (busy) for 1.5 s; other failures log the `rc` and `describeAvcapError`.
   - Requests a keyframe with `SetInfo(handle, 3, ...)` until an IDR with SPS/PPS arrives (3.5 s timeout → `Stalled`).
   - Emits Annex-B units; PTS is wall-clock derived (`(ms - firstMs) * 90`), with a minimum step of `90000/fps` when wall-clock repeats. Repeats force a keyframe.
   - `probeNeoMode()` gates 1080p; non-Pro consoles clamp to 1280×720.
2. **HTTP Annex-B** — reads H.264 from `stream.external_source_url`, paces at `90000/fps`, re-requests keyframes on parse gaps.
3. **MPEG-TS** — reads H.264 PES from `127.0.0.1:5900`, auto-detects the video PID, same pacing.

## 3. Changes made for 720p30

- `StreamQualityPreset::Balanced720p30` (1280×720, 30 fps, 4500 kbps) is now the default preset and the first item in the UI cycle (`src/ui/ui_main.cpp`, 5 presets).
- `config.example.json` gained a `stream` section (`"quality": "720p30"`); missing/unknown values fall back to 720p30; `"720p60"` still parses to the previous default.
- `buildAvcapVideoRequest` now takes `fps`; `runAvcapBackend` uses `activeFps` (clamped copy of the requested fps) for the request, logs, `readyCb_`, and the PTS minimum step (was hard-coded 60 and 450).
- The 60 fps presets (`720p60`, `720p60_low`, `540p60`, `1080p60`) are unchanged and remain selectable.

**Unverified on hardware:** the profiles 17–20 are 60 fps profile IDs. Passing `fps=30` in the request is the intended path for 1280×720@30 but has not been run on the console. If Avcap ignores or rejects 30 fps, options are: (a) find a 30 fps profile ID, or (b) capture at 60 fps and drop every other frame in `StreamEngine` before packetisation. Both require on-console evidence (KLog).

## 4. Pixel format, scaling, frame pacing

- The Avcap/HTTP/TS paths carry already-encoded H.264; pixel conversion and scaling happen inside the Avcap/VCE path (if at all), not in PSCordia code. There is no `sws_scale` in the capture or stream engine; `sws_scale` exists only in the watch-side decoder (`video_decoder_client.cpp`) and chat image cache.
- Therefore the "convert → scale → 720p" steps listed in the project brief are not implemented in C++ for the broadcast path. Any scaling to 720p is requested via the profile/request, and whether Avcap honours it is unverified.
- Frame pacing on HTTP/TS is a fixed PTS step of `90000/fps`; on Avcap it follows the capture clock with a floor of one frame interval.

## 5. Errors and limits

- No capture occurs unless `StreamEngine` is in `Mode::Broadcasting`; a failed capture sets `captureFailedPending_` and the stream is torn down, never reported active.
- `readyCb_` fires only after an IDR + SPS + PPS; Go Live readiness waits for that.
- `stop()` signals the running flag, joins the worker, and closes the Avcap handle.
- Audio is not captured; the video callback is the only media path for broadcasting.
