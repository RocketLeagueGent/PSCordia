#include "pscordia/platform/ps4_daemon_installer.hpp"
#include "pscordia/core/logger.hpp"

#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace pscordia {

namespace {

constexpr const char* kBundledDaemonBin = "/app0/assets/daemon/eboot.bin";
constexpr const char* kBundledDaemonSfo = "/app0/assets/daemon/param.sfo";
constexpr const char* kBundledPluginBin = "/app0/assets/plugins/pscordia_audio.prx";
constexpr const char* kRemotePluginsIni = "/data/GoldHEN/plugins.ini";
constexpr size_t kMaxPluginsIniBytes = 64u * 1024u;

std::string trimWhitespace(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string toLowerAsciiCopy(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool fileSizeOk(const char* path, size_t minBytes, size_t& outSize) {
    struct stat st {};
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    outSize = static_cast<size_t>(st.st_size);
    return outSize >= minBytes;
}

int connectLoopback(uint16_t port, int timeoutSec) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    timeval tv { timeoutSec, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool sendAll(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

bool readFtpReply(int ctrlFd, int& outCode, std::string& outLine) {
    outCode = 0;
    outLine.clear();

    std::string line;
    char ch = 0;
    while (true) {
        line.clear();
        while (line.size() < 512) {
            const ssize_t n = recv(ctrlFd, &ch, 1, 0);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                return false;
            }
            if (ch == '\n') {
                break;
            }
            if (ch != '\r') {
                line.push_back(ch);
            }
        }
        if (line.size() >= 3 &&
            std::isdigit(static_cast<unsigned char>(line[0])) &&
            std::isdigit(static_cast<unsigned char>(line[1])) &&
            std::isdigit(static_cast<unsigned char>(line[2]))) {
            if (line.size() == 3 || line[3] == ' ') {
                outCode = (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0');
                outLine = line;
                return true;
            }
        }
    }
}

bool sendFtpCmd(int ctrlFd, const std::string& cmd, int& outCode, std::string& outReply) {
    const std::string wire = cmd + "\r\n";
    if (!sendAll(ctrlFd, wire.data(), wire.size())) {
        return false;
    }
    return readFtpReply(ctrlFd, outCode, outReply);
}

bool parsePasvPort(const std::string& reply, uint16_t& outPort) {
    const size_t lp = reply.find('(');
    const size_t rp = reply.find(')', lp == std::string::npos ? 0 : lp);
    if (lp == std::string::npos || rp == std::string::npos || rp <= lp + 1) {
        return false;
    }
    int h1 = 0, h2 = 0, h3 = 0, h4 = 0, p1 = 0, p2 = 0;
    if (std::sscanf(reply.c_str() + lp + 1, "%d,%d,%d,%d,%d,%d",
                    &h1, &h2, &h3, &h4, &p1, &p2) != 6) {
        return false;
    }
    if (p1 < 0 || p1 > 255 || p2 < 0 || p2 > 255) {
        return false;
    }
    outPort = static_cast<uint16_t>((p1 << 8) | p2);
    return outPort > 0;
}

bool uploadFileViaFtp(int ctrlFd, const char* localPath, const char* remotePath, std::string& outErr) {
    std::ifstream in(localPath, std::ios::binary);
    if (!in.is_open()) {
        outErr = std::string("Cannot open bundled file: ") + localPath;
        return false;
    }

    int code = 0;
    std::string reply;
    if (!sendFtpCmd(ctrlFd, "PASV", code, reply) || code != 227) {
        outErr = "GoldHEN FTP PASV failed (" + std::to_string(code) + ")";
        return false;
    }

    uint16_t dataPort = 0;
    if (!parsePasvPort(reply, dataPort)) {
        outErr = "Invalid PASV reply from GoldHEN FTP";
        return false;
    }

    const int dataFd = connectLoopback(dataPort, 8);
    if (dataFd < 0) {
        outErr = "Failed to open FTP data channel on port " + std::to_string(dataPort);
        return false;
    }

    if (!sendFtpCmd(ctrlFd, std::string("STOR ") + remotePath, code, reply) ||
        (code != 150 && code != 125)) {
        close(dataFd);
        outErr = std::string("FTP STOR ") + remotePath + " rejected (" + std::to_string(code) + ")";
        return false;
    }

    std::vector<char> buf(32768);
    bool writeOk = true;
    while (in.good()) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            if (!sendAll(dataFd, buf.data(), static_cast<size_t>(got))) {
                writeOk = false;
                break;
            }
        }
    }

    shutdown(dataFd, SHUT_WR);
    close(dataFd);

    if (!readFtpReply(ctrlFd, code, reply) || !writeOk || (code != 226 && code != 250)) {
        outErr = std::string("FTP upload incomplete for ") + remotePath + " (" + std::to_string(code) + ")";
        return false;
    }
    return true;
}

bool uploadMemoryViaFtp(int ctrlFd, const std::string& data, const char* remotePath, std::string& outErr) {
    int code = 0;
    std::string reply;
    if (!sendFtpCmd(ctrlFd, "PASV", code, reply) || code != 227) {
        outErr = "GoldHEN FTP PASV failed (" + std::to_string(code) + ")";
        return false;
    }
    uint16_t dataPort = 0;
    if (!parsePasvPort(reply, dataPort)) {
        outErr = "Invalid PASV reply from GoldHEN FTP";
        return false;
    }
    const int dataFd = connectLoopback(dataPort, 8);
    if (dataFd < 0) {
        outErr = "Failed to open FTP data channel on port " + std::to_string(dataPort);
        return false;
    }
    if (!sendFtpCmd(ctrlFd, std::string("STOR ") + remotePath, code, reply) ||
        (code != 150 && code != 125)) {
        close(dataFd);
        outErr = std::string("FTP STOR ") + remotePath + " rejected (" + std::to_string(code) + ")";
        return false;
    }
    const bool writeOk = data.empty() ? true : sendAll(dataFd, data.data(), data.size());
    shutdown(dataFd, SHUT_WR);
    close(dataFd);
    if (!readFtpReply(ctrlFd, code, reply) || !writeOk || (code != 226 && code != 250)) {
        outErr = std::string("FTP upload incomplete for ") + remotePath + " (" + std::to_string(code) + ")";
        return false;
    }
    return true;
}

bool downloadFileViaFtp(int ctrlFd,
                        const char* remotePath,
                        std::string& outData,
                        size_t maxBytes,
                        bool& outNotFound,
                        std::string& outErr) {
    outData.clear();
    outNotFound = false;

    int code = 0;
    std::string reply;
    if (!sendFtpCmd(ctrlFd, "PASV", code, reply) || code != 227) {
        outErr = "GoldHEN FTP PASV failed (" + std::to_string(code) + ")";
        return false;
    }
    uint16_t dataPort = 0;
    if (!parsePasvPort(reply, dataPort)) {
        outErr = "Invalid PASV reply from GoldHEN FTP";
        return false;
    }
    const int dataFd = connectLoopback(dataPort, 5);
    if (dataFd < 0) {
        outErr = "Failed to open FTP data channel on port " + std::to_string(dataPort);
        return false;
    }
    if (!sendFtpCmd(ctrlFd, std::string("RETR ") + remotePath, code, reply)) {
        close(dataFd);
        outErr = std::string("FTP RETR ") + remotePath + " failed";
        return false;
    }
    if (code == 550) {
        close(dataFd);
        outNotFound = true;
        return false;
    }
    if (code != 150 && code != 125) {
        close(dataFd);
        outErr = std::string("FTP RETR ") + remotePath + " rejected (" + std::to_string(code) + ")";
        return false;
    }

    char buf[4096];
    bool truncated = false;
    while (true) {
        const ssize_t n = recv(dataFd, buf, sizeof(buf), 0);
        if (n > 0) {
            if (outData.size() + static_cast<size_t>(n) > maxBytes) {
                truncated = true;
                break;
            }
            outData.append(buf, static_cast<size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    close(dataFd);

    if (!readFtpReply(ctrlFd, code, reply) || truncated || (code != 226 && code != 250)) {
        outErr = std::string("FTP download incomplete for ") + remotePath + " (" + std::to_string(code) + ")";
        return false;
    }
    return true;
}

}  // namespace

std::string mergeGoldHenPluginsIni(const std::string& existingIni, const std::string& pluginPath) {
    std::vector<std::string> lines;
    {
        std::string cur;
        for (char c : existingIni) {
            if (c == '\r') {
                continue;
            }
            if (c == '\n') {
                lines.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) {
            lines.push_back(cur);
        }
    }

    const std::string targetTrim = trimWhitespace(pluginPath);
    bool hasDefaultSection = false;
    bool inDefault = false;
    size_t defaultInsertPos = 0;

    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string t = trimWhitespace(lines[i]);
        if (t.empty()) {
            continue;
        }
        if (t.front() == '[' && t.back() == ']' && t.size() >= 3u) {
            if (inDefault) {
                inDefault = false;
            }
            const std::string secLower = toLowerAsciiCopy(trimWhitespace(t.substr(1, t.size() - 2)));
            if (secLower == "default") {
                hasDefaultSection = true;
                inDefault = true;
                defaultInsertPos = i + 1;
            }
            continue;
        }
        if (inDefault) {
            defaultInsertPos = i + 1;
            if (t.front() != '#' && t.front() != ';' && t == targetTrim) {
                std::string out;
                for (const auto& l : lines) {
                    out += l;
                    out.push_back('\n');
                }
                return out;
            }
        }
    }

    if (!hasDefaultSection) {
        if (!lines.empty() && !trimWhitespace(lines.back()).empty()) {
            lines.emplace_back("");
        }
        lines.emplace_back("[default]");
        lines.push_back(targetTrim);
    } else {
        lines.insert(lines.begin() + static_cast<ptrdiff_t>(defaultInsertPos), targetTrim);
    }

    std::string out;
    for (const auto& l : lines) {
        out += l;
        out.push_back('\n');
    }
    return out;
}

bool installBundledDaemonViaGoldHenFtp(std::string& outMessage, bool spanish) {
    size_t binSize = 0;
    size_t sfoSize = 0;
    if (!fileSizeOk(kBundledDaemonBin, 16u * 1024u, binSize) ||
        !fileSizeOk(kBundledDaemonSfo, 64u, sfoSize)) {
        outMessage = spanish
            ? "Este PKG no incluye los archivos del daemon (/app0/assets/daemon)."
            : "Bundled daemon files missing in /app0/assets/daemon.";
        PSC_LOG_ERROR("DMN-INST", outMessage);
        return false;
    }

    PSC_LOG_INFO("DMN-INST", "Connecting to GoldHEN FTP (127.0.0.1:2121) to install PSCD00002 (bin=" +
                             std::to_string(binSize) + "B, sfo=" + std::to_string(sfoSize) + "B)");

    const int ctrlFd = connectLoopback(2121, 5);
    if (ctrlFd < 0) {
        outMessage = spanish
            ? "Activa el servidor FTP en GoldHEN (Ajustes -> Enable FTP Server) y pulsa [X] otra vez."
            : "Enable GoldHEN FTP Server (GoldHEN Settings -> Enable FTP) and press [X] again.";
        PSC_LOG_WARN("DMN-INST", "127.0.0.1:2121 refused: " + outMessage);
        return false;
    }

    int code = 0;
    std::string reply;
    auto fail = [&](const std::string& err) {
        close(ctrlFd);
        outMessage = err;
        PSC_LOG_ERROR("DMN-INST", err);
        return false;
    };

    if (!readFtpReply(ctrlFd, code, reply) || code != 220) {
        return fail(spanish ? "Respuesta invalida del FTP de GoldHEN." : "Unexpected GoldHEN FTP banner.");
    }

    if (!sendFtpCmd(ctrlFd, "USER anonymous", code, reply)) {
        return fail("FTP USER failed");
    }
    if (code == 331) {
        if (!sendFtpCmd(ctrlFd, "PASS anonymous", code, reply)) {
            return fail("FTP PASS failed");
        }
    }

    // Mount /system read-write via GoldHEN's built-in MTRW command (firmware-agnostic!).
    if (!sendFtpCmd(ctrlFd, "MTRW", code, reply) || (code < 200 || code >= 300)) {
        PSC_LOG_WARN("DMN-INST", "MTRW returned code=" + std::to_string(code) + " (" + reply + "), continuing...");
    }

    if (!sendFtpCmd(ctrlFd, "TYPE I", code, reply)) {
        return fail("FTP TYPE I failed");
    }

    // Create target directories (ignore 550 if already existing)
    sendFtpCmd(ctrlFd, "MKD /system/vsh/app/PSCD00002", code, reply);
    sendFtpCmd(ctrlFd, "MKD /system/vsh/app/PSCD00002/sce_sys", code, reply);

    // If an older PSCD00002 daemon is currently running, rename eboot.bin -> eboot.old before overwriting
    sendFtpCmd(ctrlFd, "DELE /system/vsh/app/PSCD00002/eboot.old", code, reply);
    if (sendFtpCmd(ctrlFd, "RNFR /system/vsh/app/PSCD00002/eboot.bin", code, reply) && code == 350) {
        sendFtpCmd(ctrlFd, "RNTO /system/vsh/app/PSCD00002/eboot.old", code, reply);
    }

    std::string upErr;
    if (!uploadFileViaFtp(ctrlFd, kBundledDaemonBin, "/system/vsh/app/PSCD00002/eboot.bin", upErr)) {
        return fail(upErr);
    }
    if (!uploadFileViaFtp(ctrlFd, kBundledDaemonSfo, "/system/vsh/app/PSCD00002/sce_sys/param.sfo", upErr)) {
        return fail(upErr);
    }

    sendFtpCmd(ctrlFd, "SITE CHMOD 755 /system/vsh/app/PSCD00002/eboot.bin", code, reply);
    sendFtpCmd(ctrlFd, "DELE /system/vsh/app/PSCD00002/eboot.old", code, reply);

    bool pluginInstalled = false;
    std::string pluginNote;
    size_t pluginSize = 0;
    if (fileSizeOk(kBundledPluginBin, 1024u, pluginSize)) {
        sendFtpCmd(ctrlFd, "MKD /data/GoldHEN", code, reply);
        sendFtpCmd(ctrlFd, "MKD /data/GoldHEN/plugins", code, reply);
        sendFtpCmd(ctrlFd, "DELE /data/GoldHEN/plugins/pscordia_audio.old", code, reply);
        if (sendFtpCmd(ctrlFd, "RNFR " + std::string(kInstalledAudioPluginPath), code, reply) && code == 350) {
            sendFtpCmd(ctrlFd, "RNTO /data/GoldHEN/plugins/pscordia_audio.old", code, reply);
        }
        std::string pErr;
        if (uploadFileViaFtp(ctrlFd, kBundledPluginBin, kInstalledAudioPluginPath, pErr)) {
            sendFtpCmd(ctrlFd, std::string("SITE CHMOD 755 ") + kInstalledAudioPluginPath, code, reply);
            sendFtpCmd(ctrlFd, "DELE /data/GoldHEN/plugins/pscordia_audio.old", code, reply);

            std::string existingIni;
            bool notFound = false;
            std::string dlErr;
            const bool gotIni = downloadFileViaFtp(ctrlFd, kRemotePluginsIni, existingIni, kMaxPluginsIniBytes, notFound, dlErr);
            if (gotIni || notFound) {
                const std::string mergedIni = mergeGoldHenPluginsIni(existingIni, kInstalledAudioPluginPath);
                std::string iniErr;
                if (uploadMemoryViaFtp(ctrlFd, mergedIni, kRemotePluginsIni, iniErr)) {
                    pluginInstalled = true;
                    PSC_LOG_INFO("DMN-INST", "Installed pscordia_audio.prx (" + std::to_string(pluginSize) +
                                             "B) and updated /data/GoldHEN/plugins.ini");
                } else {
                    pluginNote = iniErr;
                    PSC_LOG_WARN("DMN-INST", "plugins.ini upload failed: " + iniErr);
                }
            } else {
                pluginNote = dlErr;
                PSC_LOG_WARN("DMN-INST", "plugins.ini read failed: " + dlErr);
            }
        } else {
            pluginNote = pErr;
            PSC_LOG_WARN("DMN-INST", "pscordia_audio.prx upload failed: " + pErr);
        }
    }

    sendFtpCmd(ctrlFd, "QUIT", code, reply);
    close(ctrlFd);

    // Persist a sandbox-visible marker in /data/pscordia/ so sandboxed PSCD00001 knows
    // PSCD00002 is installed on next boot even when /system/vsh/app is hidden by the sandbox.
    mkdir("/data/pscordia", 0777);
    {
        std::ofstream marker(kDaemonInstalledMarkerPath, std::ios::trunc);
        if (marker.is_open()) {
            marker << "PSCD00002=" << binSize << "\n";
            if (pluginInstalled) {
                marker << "PRX=" << pluginSize << "\n";
            }
        }
    }

    PSC_LOG_INFO("DMN-INST", "PSCD00002 installed successfully to /system/vsh/app/PSCD00002/");
    if (pluginInstalled) {
        outMessage = spanish
            ? "Daemon PSCD00002 + Plugin Audio In-Game instalados! Activa 'Enable Plugins Loader' en GoldHEN y reinicia la PS4."
            : "Daemon PSCD00002 + In-Game Audio Plugin installed! Enable 'Plugins Loader' in GoldHEN and reboot PS4.";
    } else if (!pluginNote.empty()) {
        outMessage = spanish
            ? ("PSCD00002 instalado, pero fallo plugin in-game (" + pluginNote + "). Reinicia la PS4.")
            : ("PSCD00002 installed, but in-game plugin failed (" + pluginNote + "). Reboot PS4.");
    } else {
        outMessage = spanish
            ? "Daemon PSCD00002 instalado! Reinicia la PS4 una vez para activar voz en segundo plano."
            : "Daemon PSCD00002 installed! Reboot your PS4 once to enable background voice while gaming.";
    }
    return true;
}

bool probeDaemonInstalledViaGoldHenFtp(const char* titleId) {
    if (!titleId || !*titleId) {
        return false;
    }
    const int ctrlFd = connectLoopback(2121, 1);
    if (ctrlFd < 0) {
        return false;
    }

    int code = 0;
    std::string reply;
    bool found = false;
    if (readFtpReply(ctrlFd, code, reply) && code == 220) {
        if (sendFtpCmd(ctrlFd, "USER anonymous", code, reply)) {
            if (code == 331) {
                sendFtpCmd(ctrlFd, "PASS anonymous", code, reply);
            }
            const std::string remoteBin = std::string("/system/vsh/app/") + titleId + "/eboot.bin";
            if (sendFtpCmd(ctrlFd, "SIZE " + remoteBin, code, reply) && code == 213) {
                const size_t sp = reply.find(' ');
                if (sp != std::string::npos) {
                    const long long sz = std::strtoll(reply.c_str() + sp + 1, nullptr, 10);
                    if (sz > 16384) {
                        found = true;
                    }
                }
            }
        }
        sendFtpCmd(ctrlFd, "QUIT", code, reply);
    }
    close(ctrlFd);

    if (found) {
        mkdir("/data/pscordia", 0777);
        std::ofstream marker(kDaemonInstalledMarkerPath, std::ios::trunc);
        if (marker.is_open()) {
            marker << titleId << "=ftp_verified\n";
        }
        PSC_LOG_INFO("DMN-INST", std::string("Verified ") + titleId + " via local GoldHEN FTP; wrote marker");
    }
    return found;
}

}  // namespace pscordia
