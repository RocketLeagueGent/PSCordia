# Firmware Compatibility — PSCordia on PS4 CUH-1216A

Date: 2026-12-29
Target console: PlayStation 4 CUH-1216A, hardware identifier Belize B0, jailbreak GoldHEN, network reachable at `192.168.0.50`.
Target firmware: **14.05** (operator-stated). No downgrade or update was performed.

## 1. Verification status

**Firmware 14.05 is not independently verified from the console.** Read-only probes were made over the console's GoldHEN FTP/network services; none of the sources below exposed a firm authoritative firmware version string.

| Source (read-only) | Result |
|---|---|
| `/data/UnityOrbisBridge.log` | Contains `Currently running on PlayStation 4 (14.02)` dated 2026-11-17. This is a historical third-party plugin log, **not** an authoritative live probe, and conflicts with the operator-stated 14.05. |
| `/system_data/vshlog/vshlog.0.txt` | Latest boot entries show `build#1286638, MAIN_SOC` (2026-12-29) and earlier builds 1285691/1285097; no firmware version string. |
| `/system_data/vshlog/vshlog.1..3.txt` | Older builds 1285097/1282627/1280891; no firmware version string. |
| `/data/sce_logs/log.bin` (16 MB) | ASCII scan found no `14.0x`, `SystemSw`, or `firmware` strings. |
| `/data/PS4UPDATE.PUP` | File present (503,323,648 bytes); header magic only, no version string read. |
| KLog samples (ports 3232, 71,341 and 16,582 bytes) | `[bb_probe]` telemetry only (59.94 Hz); no version string. |
| Other paths checked | `/system_data/priv/etc/` empty, `/user/system/etc/` no version file, `/proc/version` unavailable, no `/data/GoldHEN/version*`. |

Authoritative confirmation requires the console UI: **Settings → System → System Information** (or the GoldHEN settings screen). That value must be recorded before any firmware-specific claim is treated as verified. Web searches did not produce a reliable build-number → firmware mapping, so `build#1286638` is not used as proof of 14.05.

## 2. GoldHEN evidence from the live console

Readable over anonymous FTP:

- `/data/GoldHEN/config.ini`: `BinLoader Enabled = 1`, `FTPServer Enabled = 1`, `KLogServer TTYRedirect = 1`.
- `/data/GoldHEN/plugins.ini` present.
- `/data/vcfg_launcher.log`: `jailbreak rc=0`, `VCFG ID: 88E40C70`.
- `/data/Loader_Logs.txt` present.
- Open ports: TCP 2121 (FTP), 9090 (BinLoader; no banner observed), 3232 (KLog).

No GoldHEN or system files were modified.

## 3. System libraries (existence only)

FTP listing confirmed the following under `/system/common/lib/`:

`libSceAvcap.sprx`, `libSceIpmi.sprx`, `libSceAudioOut.sprx`, `libSceAudioIn.sprx`, `libSceAudiodec.sprx`, `libSceAudiodecCpu.sprx`, `libSceAjm.sprx`, `libSceSysmodule.sprx`.
`/system/sys/orbis_audiod.elf` is present.

Existence does not prove the exports are callable from a GoldHEN-enabled app on 14.05. `libSceAvcap.sprx` exports (`sceVshAvcapInit/Term/Open/Start/Stop/Close/ReadVideo/GetInfo/SetInfo`) are resolved dynamically at runtime; none have been confirmed loaded on this console in this session.

## 4. Firmware-sensitive code and isolation

| Area | Code | Firmware dependency | Status on 14.05 |
|---|---|---|---|
| Capture request layout | `src/platform/ps4_video_capture.cpp` `buildAvcapVideoRequest` (66 × uint32, 0x108 bytes) | Reverse-engineered from retail `libSceAvcap`; exact meaning of `0x80a7000a` unconfirmed | Unverified on hardware |
| Capture profile selection | `avcapProfileForHeight` | Profiles 17–20 are the RemotePlay/60 fps IDs; 17=360p, 18=540p, 19=720p, 20=1080p (NeoMode) | Unverified |
| Frame rate field | `buildAvcapVideoRequest(..., int fps)` and `activeFps` | Previously hard-coded 60; now passes the requested fps (30 for the default preset) inside the same profiles | **Unverified** — 30 fps inside 60 fps profile IDs may be rejected or ignored; only on-console testing settles it |
| PTS pacing | Avcap path fallback step `90000 / activeFps`; HTTP/MPEG-TS `90000 / fps_` | Timing math only, no firmware API | Host-testable |
| Dynamic symbol resolution | `sceKernelLoadStartModule`/`dlsym`-style lookup of `libSceAvcap` | Depends on firmware export names | Unverified |
| 1080p clamp | `probeNeoMode()` → falls back to 1280x720 | Depends on hardware model (CUH-1216A is not Pro) | Expected to clamp on Belize B0 |

All firmware-specific logic stays in `src/platform/ps4_video_capture.cpp`; the stream engine consumes only Annex-B H.264 with 90 kHz PTS. No firmware-specific offsets exist elsewhere in the repository, and no code edits require changing GoldHEN.

## 5. Network / internet preservation

The implementation adds no firewall, DNS, TLS, or routing changes to the console. Capture uses local system libraries only; Discord transport uses the existing `mbetls`/libcurl WebSocket and UDP paths already present in PSCordia. Online connectivity (Discord REST/Gateway/Voice) has not been exercised end-to-end in this session; the earlier `14.02` log line does not establish that 14.05 breaks any service.

## 6. Open items

1. Read the firmware from the console UI and record it here as verified (14.05 expected).
2. Load the built PSCordia daemon on the console and capture KLog around `libSceAvcap` init/open; record `rc` codes and whether `fps=30` is accepted.
3. Determine whether 720p30 requires a different profile ID or must be derived by capturing 60 fps and dropping/transcoding frames.
4. Confirm Discord Gateway/Voice/Go Live reachability from the console network.
