#include "core/socket.h"

namespace vircam {
namespace {

void EnsureWinsock() {
    static const bool started = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)started;
}

} // namespace

Socket::~Socket() {
    Close();
}

Socket::Socket(Socket&& other) noexcept {
    handle_ = other.handle_;
    other.handle_ = INVALID_SOCKET;
}

Socket& Socket::operator=(Socket&& other) noexcept {
    if (this != &other) {
        Close();
        handle_ = other.handle_;
        other.handle_ = INVALID_SOCKET;
    }
    return *this;
}

bool Socket::Connect(const char* host, uint16_t port) {
    EnsureWinsock();
    Close();

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* addresses = nullptr;
    char portText[16];
    snprintf(portText, sizeof(portText), "%u", port);
    if (getaddrinfo(host, portText, &hints, &addresses) != 0 || addresses == nullptr) {
        return false;
    }

    handle_ = socket(addresses->ai_family, addresses->ai_socktype, addresses->ai_protocol);
    bool connected = false;
    if (handle_ != INVALID_SOCKET) {
        connected = connect(handle_, addresses->ai_addr, (int)addresses->ai_addrlen) == 0;
        if (connected) {
            int noDelay = 1;
            setsockopt(handle_, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
        }
    }
    freeaddrinfo(addresses);
    if (!connected) {
        Close();
    }
    return connected;
}

void Socket::Close() {
    if (handle_ != INVALID_SOCKET) {
        shutdown(handle_, SD_BOTH);
        closesocket(handle_);
        handle_ = INVALID_SOCKET;
    }
}

void Socket::SetReceiveTimeout(DWORD milliseconds) {
    if (handle_ != INVALID_SOCKET) {
        DWORD timeout = milliseconds;
        setsockopt(handle_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    }
}

bool Socket::ReceiveAll(void* data, size_t size) {
    auto* bytes = static_cast<uint8_t*>(data);
    while (size > 0) {
        int received = recv(handle_, (char*)bytes, (int)(size > 1 << 20 ? 1 << 20 : size), 0);
        if (received <= 0) {
            return false;
        }
        bytes += received;
        size -= static_cast<size_t>(received);
    }
    return true;
}

bool Socket::SendAll(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (size > 0) {
        int sent = send(handle_, (const char*)bytes, (int)(size > 1 << 20 ? 1 << 20 : size), 0);
        if (sent <= 0) {
            return false;
        }
        bytes += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

bool PacketConnection::Read(Packet& packet) {
    protocol::Header header{};
    if (!socket_.ReceiveAll(&header, sizeof(header)) || header.magic != protocol::kMagic
        || header.length > 64u * 1024 * 1024) {
        return false;
    }
    packet.type = static_cast<protocol::PacketType>(header.type);
    packet.flags = header.flags;
    packet.timestampUs = header.timestampUs;
    packet.payload.resize(header.length);
    return header.length == 0 || socket_.ReceiveAll(packet.payload.data(), header.length);
}

bool PacketConnection::Write(protocol::PacketType type, const void* payload, uint32_t length, int64_t timestampUs, uint8_t flags) {
    protocol::Header header{};
    header.magic = protocol::kMagic;
    header.length = length;
    header.timestampUs = timestampUs;
    header.type = static_cast<uint8_t>(type);
    header.flags = flags;
    std::lock_guard<std::mutex> lock(writeMutex_);
    return socket_.SendAll(&header, sizeof(header)) && (length == 0 || socket_.SendAll(payload, length));
}

} // namespace vircam
