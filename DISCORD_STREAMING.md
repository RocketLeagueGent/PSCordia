# Discord Streaming (Go Live) — PSCordia

Date: 2026-12-29

This document maps the Discord streaming code that exists in PSCordia's source. It separates what the code does from what has been verified against live Discord servers. **No live Discord Go Live session has been run in this session.** The payload names and opcodes below are the ones the repository already sends and parses; they are not independently verified against current Discord protocol documentation here.

## 1. Separation of concerns

| Layer | Code | Responsibility |
|---|---|---|
| Main Discord Gateway | `src/discord/gateway_client.cpp` | Sends stream control ops; receives stream lifecycle events |
| Stream signaling / media | `src/voice/stream_engine.cpp` | Stream Gateway WebSocket, UDP discovery, handshake, DAVE, RTP/RTCP, publish |
| Capture | `src/platform/ps4_video_capture.cpp` | Supplies Annex-B H.264 access units with 90 kHz PTS |
| Daemon IPC | `src/daemon/daemon_runtime.cpp` | Maps `start_go_live` / `watch_stream` / `stop_stream` to gateway and engine calls |

Capture knows nothing about Discord. The engine accepts only encoded Annex-B H.264, so the stream protocol can change without touching capture or the encoder.

## 2. Gateway signaling (as implemented)

`GatewayClient` uses `wss://<endpoint>/?v=8` for the main Gateway. Stream-related outbound ops:

- `sendStreamCreate`: `op 18`, `d`: `type` (`"guild"` or `"call"` for DM/`@me`), `guild_id` (`null` for DM), `channel_id`, `preferred_region: null`.
- `sendStreamDelete`: `op 19`, `d`: `stream_key`.
- `sendStreamWatch`: `op 20`, `d`: `stream_key`.
- `sendStreamSetPaused`: `op 22`, `d`: `stream_key`, `paused`.

Inbound events handled:

- `STREAM_CREATE`: reads `stream_key`, `rtc_server_id`, `rtc_channel_id` (fallback `channel_id`).
- `STREAM_SERVER_UPDATE`: reads `stream_key`, `endpoint`, `token`.
- `STREAM_DELETE`: reads `stream_key`.

Flow from the daemon:

1. `start_go_live` requires an existing voice session (`guild`, `channel`, self user id, voice session id). Bot accounts get a warning because Discord blocks Go Live for bot accounts.
2. Stream key is derived locally as `call:<channel>:<self>` for DM calls or `guild:<guild>:<channel>:<self>` otherwise; `sendStreamCreate` is issued.
3. `beginBroadcast` arms the stream engine. `STREAM_CREATE` gives RTC server/channel ids; `STREAM_SERVER_UPDATE` gives the stream endpoint/token. Both must arrive before the engine thread starts (`tryStartIfReadyLocked`).
4. `stop_stream` sends `STREAM_DELETE` for the active key and stops the engine.

Streaming is not the same as joining voice: the engine opens a separate stream WebSocket after `STREAM_SERVER_UPDATE`, and broadcasting is only reported after the stream handshake, capture readiness, and the video-active message are sent.

## 3. Stream Gateway handshake (as implemented)

`StreamEngine::gatewayLoop` connects a second WebSocket to the stream endpoint (`www://` path resolves to `wss://<endpoint>/?v=8` in the same way as the main gateway). It sends op 26 DAVE key package when required and processes:

- **op 2 Ready**: requires `ssrc`, `ip`, `port`, and at least one supported `modes` entry. Supported AEAD modes: `aead_aes256_gcm_rtpsize` (preferred) or `aead_xchacha20_poly1305_rtpsize`. On Ready the engine sets `selfSsrc_ = ssrc`, `videoSsrc_ = ssrc + 1`, `rtxSsrc_ = ssrc + 2`, random RTP sequence starts, and runs UDP discovery.
- **UDP discovery**: 74-byte request, big-endian header `(1, 70)` and the SSRC at offset 4. The 74-byte reply must start with `(2, 70)`; IP is the NUL-terminated string at offset 8 and port is big-endian at offset 72.
- **op 1 Select Protocol**: sent after discovery. `protocol: "udp"`, `data: {address, port, mode}`, codecs: Opus payload 120; H.264 payload 101 with RTX 102 (`encode: true, decode: true`); VP8 payload 103 with RTX 104 (`encode: false, decode: true`).
- **op 4 Session Description**: requires a 32-element numeric `secret_key` and `mode` matching the selected AEAD mode. Reads `dave_protocol_version`; unsupported values fail closed. Initializes the DAVE session with a group id derived from RTC server id, RTC channel id and stream key; in broadcast mode registers the video SSRC as H.264.
- Further DAVE ops handled on the stream WS: 21/22 transitions, 24/25/27/29 epochs, and 26 key packages. Invalid or failed DAVE negotiation aborts the stream, never silently downgrading encryption.
- **op 12 Client Connect / media update**: receives remote client state and remote `video_ssrc`/`rtx_ssrc` for watching. For publishing, the engine sends `op 12` with `audio_ssrc`, `video_ssrc`, `rtx_ssrc`, `video_codec: "H264"`, and a `streams` entry (`type:"video"`, `rid:"100"`, `ssrc`, `rtx_ssrc`, `active:true`, `quality:100`, `max_resolution:{type:"fixed",width,height}`, `max_framerate`, `max_bitrate` in bps).

## 4. Broadcast readiness and media

- `beginBroadcast` starts `Ps4VideoCapture` with the resolved stream quality (`capW/capH/capFps/capBitrateKbps` from `config.stream.quality`).
- The engine does not send video-active until capture reports Ready, which requires an IDR with SPS and PPS. Until then status is `Connecting`, not `Broadcasting`.
- On Ready the engine sends stream `op 12` with `active: true` and the configured resolution/fps/bitrate, requests a keyframe, and only then sets status `Broadcasting`.
- On capture failure the pending Ready flag is cleared, status becomes `Error`, and the stream WebSocket is stopped. On capture EOF the engine sends `op 12` with `active:false` and `video_ssrc:0`.
- On stop, workers are joined, capture is stopped, DAVE state and the UDP socket are released.

### Video path

1. Capture callback delivers an Annex-B access unit and PTS (90 kHz).
2. `publishEncodedH264` gates on DAVE readiness; if DAVE video encryption is not ready the frame is skipped (`txVideoDaveFailCount_` logged) and a keyframe is requested.
3. `dave_.encryptVideoFrame(videoSsrc_, annexB, len, daveOut)` produces the media payload.
4. NAL units are split on 3/4-byte start codes. Each NAL is sent as a single RTP packet when `<= kMaxRtpPayload` (1150 bytes), otherwise as RFC 6184 FU-A fragments.
5. RTP header: version 2, payload type 101 H.264, marker on the last packet of the access unit, RTP timestamp = 90 kHz PTS, SSRC = `videoSsrc_`.
6. Packets are encrypted as AEAD with the session `secret_key`: AES-256-GCM (`mbedtls_gcm`) with 12-byte nonce built from a 32-bit counter and 4-byte nonce suffix appended after ciphertext+16-byte tag; or XChaCha20-Poly1305 (`libsodium`). Unencrypted media is never sent.
7. Sent packets are cached in an RTX ring; RTCP PLI/NACK handling can retransmit via the RTX payload type. Sender Reports are sent from the media loop (see `sendRtcpSenderReport`).
8. Pacing: batches of 6 RTP packets sleep 150 microseconds to avoid UDP bursts; capture side supplies pacing.

### Watching

The same engine supports watch mode: after `op 4`, it sends media sink wants, requests a PLI for the remote video SSRC, decrypts incoming RTP, reassembles H.264/VP8, and forwards complete frames to the video decoder. Watch and broadcast share transport/DAVE code but use different SSRC registrations and media directions.

## 5. What is verified vs unverified

Verified from source only:

- The exact outbound payload fields, opcodes, state checks, AEAD construction, RFC 6184 packetisation, and failure-closed DAVE behavior described above exist in the repository.
- No hardcoded bot token or bypass of Discord authentication is present in this path; the user account/token comes from existing auth code and is not logged here.
- Capture is gated by config quality; Go Live state only reaches `Broadcasting` after a valid IDR/SPS/PPS and `op 12` send.

**Not verified in this session:**

- That current Discord servers accept `op 18/19/20/22`, stream `op 12`, `STREAM_CREATE` field casing (e.g. `rtc_channel_id` vs server variants), DAVE version negotiation, or the derived stream key format.
- That `computeStreamDaveGroupId` matches Discord's current derivation.
- That H.264 1280x720@30 encoded by this pipeline is accepted/transcoded by Discord Go Live.
- That RTCP/RTX and reconnection survive real packet loss/session expiry.
- That a user can view the PS4 stream in the Discord client.

No claim of a working Discord Go Live broadcast is made until an on-console test records those results. To re-verify, run a real user-account voice session, start Go Live from the UI, and capture daemon logs + a second Discord client viewing the stream.
