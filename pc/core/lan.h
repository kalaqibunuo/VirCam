#pragma once
#include <string>
#include <vector>

namespace vircam {

// Finds phones on the local network that have "same-Wi-Fi sharing" enabled: sends a UDP discovery
// probe (protocol::kWifiDiscoveryRequest to protocol::kWifiDiscoveryPort) to every up IPv4
// subnet broadcast address plus 255.255.255.255, and returns the sender IPv4 addresses of phones
// that answered within timeoutMs (most replies arrive in a few milliseconds).
std::vector<std::string> DiscoverWifiPhones(int timeoutMs = 1200);

} // namespace vircam
