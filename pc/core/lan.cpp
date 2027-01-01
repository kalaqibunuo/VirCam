#include "core/lan.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>

#include "common/protocol.h"

namespace vircam {
namespace {

void EnsureWinsock() {
    static const bool started = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)started;
}

std::string AddressText(uint32_t hostOrderAddress) {
    char text[32];
    snprintf(text, sizeof(text), "%u.%u.%u.%u",
             (hostOrderAddress >> 24) & 0xFF, (hostOrderAddress >> 16) & 0xFF,
             (hostOrderAddress >> 8) & 0xFF, hostOrderAddress & 0xFF);
    return text;
}

// Broadcast target per up IPv4 adapter (computed from the on-link prefix), plus the limited
// broadcast address as a fallback for routes that only cover one interface.
std::vector<std::string> BroadcastAddresses() {
    std::vector<std::string> result;
    ULONG bufferSize = 16 * 1024;
    std::vector<unsigned char> buffer;
    PIP_ADAPTER_ADDRESSES adapters = nullptr;
    for (int attempt = 0; attempt < 4; ++attempt) {
        buffer.resize(bufferSize);
        ULONG size = bufferSize;
        const ULONG status = GetAdaptersAddresses(
                AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &size);
        if (status == ERROR_SUCCESS) {
            adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
            break;
        }
        if (status != ERROR_BUFFER_OVERFLOW) {
            break;
        }
        bufferSize = std::max<ULONG>(size + 16 * 1024, bufferSize * 2);
    }
    if (adapters != nullptr) {
        for (PIP_ADAPTER_ADDRESSES adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
            if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK || adapter->IfType == IF_TYPE_TUNNEL
                    || adapter->OperStatus != IfOperStatusUp) {
                continue;
            }
            for (PIP_ADAPTER_UNICAST_ADDRESS unicast = adapter->FirstUnicastAddress; unicast != nullptr;
                 unicast = unicast->Next) {
                if (unicast->Address.lpSockaddr == nullptr || unicast->Address.lpSockaddr->sa_family != AF_INET) {
                    continue;
                }
                const auto* sin = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
                const uint32_t address = ntohl(sin->sin_addr.s_addr);
                if ((address >> 16) == 0xA9FEu) { // 169.254.x.x link-local: nothing to find there
                    continue;
                }
                const int prefix = unicast->OnLinkPrefixLength;
                if (prefix <= 0 || prefix >= 31) {
                    continue;
                }
                const uint32_t mask = ~0u << (32 - prefix);
                const uint32_t broadcast = address | ~mask;
                if (broadcast == address) {
                    continue;
                }
                const std::string text = AddressText(broadcast);
                if (std::find(result.begin(), result.end(), text) == result.end()) {
                    result.push_back(text);
                }
            }
        }
    }
    if (std::find(result.begin(), result.end(), "255.255.255.255") == result.end()) {
        result.push_back("255.255.255.255");
    }
    return result;
}

} // namespace

std::vector<std::string> DiscoverWifiPhones(int timeoutMs) {
    EnsureWinsock();
    std::vector<std::string> phones;
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        return phones;
    }
    BOOL yes = TRUE;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = 0;
    if (bind(sock, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        closesocket(sock);
        return phones;
    }

    const std::string request = protocol::kWifiDiscoveryRequest;
    for (const std::string& broadcast : BroadcastAddresses()) {
        sockaddr_in target{};
        target.sin_family = AF_INET;
        target.sin_port = htons(protocol::kWifiDiscoveryPort);
        if (inet_pton(AF_INET, broadcast.c_str(), &target.sin_addr) == 1) {
            sendto(sock, request.data(), static_cast<int>(request.size()), 0,
                   reinterpret_cast<const sockaddr*>(&target), sizeof(target));
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
            break;
        }
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(sock, &readSet);
        timeval tv{static_cast<long>(remaining / 1000), static_cast<long>((remaining % 1000) * 1000)};
        const int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (ready <= 0) {
            break;
        }
        char buffer[256] = {};
        sockaddr_in from{};
        int fromLength = sizeof(from);
        const int received = recvfrom(sock, buffer, sizeof(buffer) - 1, 0,
                                      reinterpret_cast<sockaddr*>(&from), &fromLength);
        if (received <= 0) {
            continue;
        }
        const std::string reply(buffer, static_cast<size_t>(received));
        if (reply.rfind(protocol::kWifiDiscoveryReply, 0) != 0) {
            continue;
        }
        const std::string address = AddressText(ntohl(from.sin_addr.s_addr));
        if (std::find(phones.begin(), phones.end(), address) == phones.end()) {
            phones.push_back(address);
        }
    }
    closesocket(sock);
    return phones;
}

} // namespace vircam
