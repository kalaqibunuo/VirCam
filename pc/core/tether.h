#pragma once
#include <string>
#include <vector>

namespace vircam {

// USB tethering fallback transport (M4): when USB debugging / adb is unavailable, the phone can
// share its network over the same USB cable (Android "USB 网络共享"). Windows then exposes a USB
// network adapter (RNDIS / NCM) where the phone is the gateway of a point-to-point IPv4 link, and
// the phone app listens on protocol::kTetherPort on that link.

// True when a USB tethering network adapter is present and up.
bool HasTetherAdapter();

// IPv4 addresses to try for the phone's TCP listener: gateways of the up USB tethering adapters,
// most likely first. Empty when no tethering adapter is present.
std::vector<std::string> FindTetherGateways();

} // namespace vircam
