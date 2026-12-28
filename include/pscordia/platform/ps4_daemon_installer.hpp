#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace pscordia {

enum class FtpDownloadStatus {
    Complete,
    MissingConfirmed,
    Error
};

struct FtpDownloadResult {
    FtpDownloadStatus status = FtpDownloadStatus::Error;
    std::string data;
    std::string error;
};

/**
 * Installs or updates the bundled background daemon (PSCD00002) from
 * /app0/assets/daemon/{eboot.bin, param.sfo} to /system/vsh/app/PSCD00002/
 * and the GoldHEN in-game audio bridge plugin (pscordia_audio.prx) to
 * /data/GoldHEN/plugins/ using staged temp files + checked swap/rollback.
 *
 * Firmware-agnostic (works on 5.05 through 12.52+/14.04) and strictly opt-in.
 */
bool installBundledDaemonViaGoldHenFtp(std::string& outMessage, bool spanish);

/**
 * Fast loopback probe against GoldHEN FTP (127.0.0.1:2121) to check whether
 * /system/vsh/app/<titleId>/eboot.bin exists outside the PS4 app sandbox.
 */
bool probeDaemonInstalledViaGoldHenFtp(const char* titleId);

/**
 * Safely merges a plugin path into GoldHEN's plugins.ini under [default],
 * preserving UTF-8 BOM, original line endings (CRLF/LF), existing sections,
 * comments, and entries without duplicating.
 */
std::string mergeGoldHenPluginsIni(const std::string& existingIni, const std::string& pluginPath);

/**
 * Strict FTP helpers exposed for loopback fault-injection tests (FTP-1..FTP-3).
 */
FtpDownloadResult ftpDownloadFromLoopback(uint16_t port,
                                          const std::string& remotePath,
                                          size_t maxBytes,
                                          int totalTimeoutSec = 10);

constexpr const char* kDaemonInstalledMarkerPath = "/data/pscordia/daemon_installed.txt";
constexpr const char* kInstalledAudioPluginPath = "/data/GoldHEN/plugins/pscordia_audio.prx";
constexpr size_t kMaxPluginsIniBytes = 64u * 1024u;

}  // namespace pscordia
