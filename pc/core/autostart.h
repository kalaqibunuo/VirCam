#pragma once
#include <string>

namespace vircam {

// Per-user autostart entry: HKCU\Software\Microsoft\Windows\CurrentVersion\Run\VirCam.
bool IsAutostartEnabled();
// Enables or removes the autostart entry. An empty exePath means the current executable.
bool SetAutostart(bool enabled, const std::wstring& exePath = {});

} // namespace vircam
