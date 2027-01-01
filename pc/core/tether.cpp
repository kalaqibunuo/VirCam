#include "core/tether.h"

#include <algorithm>
#include <cstdio>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>

namespace vircam {
namespace {

struct TetherScan {
    bool adapterPresent = false;
    std::vector<std::string> gateways;
};

std::string LowerAscii(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return text;
}

std::string NarrowWide(const wchar_t* text) {
    if (text == nullptr || *text == L'\0') {
        return {};
    }
    const int length = WideCharToMultiByte(CP_ACP, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1) {
        return {};
    }
    std::string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_ACP, 0, text, -1, result.data(), length, nullptr, nullptr);
    result.resize(static_cast<size_t>(length - 1));
    return result;
}

// Windows describes phone tethering adapters as "Remote NDIS Compatible Device", "Remote NDIS based
// Internet Sharing Device", "CDC NCM", "USB NCM" or similar. Generic USB Ethernet dongles on a LAN
// are deliberately not matched.
bool LooksLikeTetherAdapter(const IP_ADAPTER_ADDRESSES* adapter) {
    const std::string description = LowerAscii(NarrowWide(adapter->Description));
    const std::string friendly = LowerAscii(NarrowWide(adapter->FriendlyName));
    for (const std::string* text : {&description, &friendly}) {
        if (text->find("rndis") != std::string::npos || text->find("remote ndis") != std::string::npos
                || text->find("ncm") != std::string::npos || text->find("tether") != std::string::npos
                || text->find("android usb") != std::string::npos) {
            return true;
        }
    }
    return false;
}

TetherScan ScanTether() {
    TetherScan result;
    ULONG bufferSize = 16 * 1024;
    std::vector<unsigned char> buffer;
    PIP_ADAPTER_ADDRESSES adapters = nullptr;
    for (int attempt = 0; attempt < 4; ++attempt) {
        buffer.resize(bufferSize);
        ULONG size = bufferSize;
        const ULONG status = GetAdaptersAddresses(
                AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS,
                nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &size);
        if (status == ERROR_SUCCESS) {
            adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
            break;
        }
        if (status != ERROR_BUFFER_OVERFLOW) {
            return result;
        }
        bufferSize = std::max<ULONG>(size + 16 * 1024, bufferSize * 2);
    }
    if (adapters == nullptr) {
        return result;
    }

    for (PIP_ADAPTER_ADDRESSES adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
        if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK || adapter->IfType == IF_TYPE_TUNNEL) {
            continue;
        }
        if (!LooksLikeTetherAdapter(adapter) || adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        result.adapterPresent = true;
        for (PIP_ADAPTER_GATEWAY_ADDRESS gateway = adapter->FirstGatewayAddress; gateway != nullptr;
             gateway = gateway->Next) {
            if (gateway->Address.lpSockaddr == nullptr || gateway->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            const auto* sin = reinterpret_cast<const sockaddr_in*>(gateway->Address.lpSockaddr);
            const auto* octets = reinterpret_cast<const unsigned char*>(&sin->sin_addr);
            char text[32];
            snprintf(text, sizeof(text), "%u.%u.%u.%u", octets[0], octets[1], octets[2], octets[3]);
            const std::string address = text;
            if (address != "0.0.0.0"
                    && std::find(result.gateways.begin(), result.gateways.end(), address) == result.gateways.end()) {
                result.gateways.push_back(address);
            }
        }
    }
    return result;
}

} // namespace

bool HasTetherAdapter() {
    return ScanTether().adapterPresent;
}

std::vector<std::string> FindTetherGateways() {
    TetherScan scan = ScanTether();
    if (scan.adapterPresent && scan.gateways.empty()) {
        // AOSP USB tethering assigns the phone 192.168.42.129; only used when the gateway is missing.
        scan.gateways.push_back("192.168.42.129");
    }
    return scan.gateways;
}

} // namespace vircam
