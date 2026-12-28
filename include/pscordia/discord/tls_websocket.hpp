#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace pscordia {

enum class WsOpcode : uint8_t {
    Continuation = 0x0,
    Text         = 0x1,
    Binary       = 0x2,
    Close        = 0x8,
    Ping         = 0x9,
    Pong         = 0xA
};

struct WsFrame {
    WsOpcode opcode = WsOpcode::Text;
    std::vector<uint8_t> payload;
    uint16_t closeCode = 0;
    std::string closeReason;
};

/**
 * Cliente WebSocket RFC 6455 sobre TLS (mbedTLS 2.x/3.x) compatible con Orbis OS.
 * Soporta frames Text (JSON) y Binary (MLS DAVE).
 */
class TlsWebSocket {
public:
    TlsWebSocket() = default;
    ~TlsWebSocket();

    TlsWebSocket(const TlsWebSocket&) = delete;
    TlsWebSocket& operator=(const TlsWebSocket&) = delete;

    bool connect(const std::string& wssUrl,
                 const std::string& caBundlePath,
                 bool verifyTls,
                 const std::string& userAgent,
                 std::string& outError,
                 const std::string& httpProxyUrl = "");

    void requestStop();
    void close(uint16_t code = 1000);
    bool isConnected() const { return connected_.load(std::memory_order_acquire); }

    bool sendText(const std::string& text);
    bool sendBinary(const uint8_t* data, size_t len);

    int pollFrame(WsFrame& outFrame, int timeoutMs = 50);

private:
    void setActiveSocketFd(int fd);
    void clearActiveSocketFd(int expectedFd = -1);
    bool connectTcpIpv4Cancelable(const std::string& host,
                                  const std::string& port,
                                  int& outFd,
                                  std::string& outResolvedIp,
                                  std::string& outError);
    bool connectTcpViaHttpProxyCancelable(const std::string& proxyUrl,
                                          const std::string& targetHost,
                                          const std::string& targetPort,
                                          int& outFd,
                                          std::string& outResolvedIp,
                                          std::string& outError);
    struct Impl;
    Impl* impl_ = nullptr;
    std::atomic<bool> connected_{false};
    std::atomic<bool> cancelRequested_{false};
    std::mutex sockFdMutex_;
    int rawSocketFd_ = -1;
    std::mutex writeMutex_;

    bool sendRawFrame(WsOpcode opcode, const uint8_t* data, size_t len);
    bool sendAll(const uint8_t* data, size_t len);
    int recvExact(uint8_t* dst, size_t len, int firstByteTimeoutMs);
    static bool parseWssUrl(const std::string& url,
                            std::string& host,
                            std::string& port,
                            std::string& pathAndQuery);
};

}  // namespace pscordia
