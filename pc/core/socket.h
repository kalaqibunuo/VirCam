#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>

#include "common/protocol.h"

namespace vircam {

class Socket {
public:
    Socket() = default;
    ~Socket();
    Socket(Socket&& other) noexcept;
    Socket& operator=(Socket&& other) noexcept;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    // Blocking TCP connect to a numeric IPv4 address or host name.
    bool Connect(const char* host, uint16_t port);
    void Close();
    bool IsValid() const { return handle_ != INVALID_SOCKET; }

    // Both block until done; false when the connection broke or the receive timeout elapsed.
    bool ReceiveAll(void* data, size_t size);
    bool SendAll(const void* data, size_t size);
    // 0 = wait forever.
    void SetReceiveTimeout(DWORD milliseconds);

private:
    SOCKET handle_ = INVALID_SOCKET;
};

struct Packet {
    protocol::PacketType type = protocol::PacketType::VideoFrame;
    uint8_t flags = 0;
    int64_t timestampUs = 0;
    std::vector<uint8_t> payload;
};

// The framed vircam::protocol stream over a socket.
class PacketConnection {
public:
    PacketConnection() = default;
    explicit PacketConnection(Socket&& socket) : socket_(std::move(socket)) {}
    bool IsValid() const { return socket_.IsValid(); }
    void Close() { socket_.Close(); }
    void SetReceiveTimeout(DWORD milliseconds) { socket_.SetReceiveTimeout(milliseconds); }

    // Blocking; false when the connection broke or the peer sent garbage.
    bool Read(Packet& packet);
    bool Write(protocol::PacketType type, const void* payload, uint32_t length, int64_t timestampUs = 0, uint8_t flags = 0);

private:
    Socket socket_;
    std::mutex writeMutex_;
};

} // namespace vircam
