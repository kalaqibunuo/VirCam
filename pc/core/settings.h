#pragma once
#include <cstdint>
#include <string>

namespace vircam {

// What the PC asks the phone to stream. The phone remembers the camera itself; these values are
// the PC's preference, persisted in HKCU\Software\VirCam and sent as a `settings` command.
struct VideoSettings {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 30;         // upper bound; the phone picks the nearest supported rate
    uint32_t bitrateKbps = 0;  // 0 = the phone's default for the resolution
    bool mirror = false;
    int orientation = -1;      // -1 = follow the phone's sensors, else 0/90/180/270 (clockwise from upright)

    bool operator==(const VideoSettings&) const = default;
};

VideoSettings LoadSettings();                 // registry values, or the defaults
void SaveSettings(const VideoSettings& settings);

// The JSON control message that makes the phone apply `settings`.
std::string SettingsCommand(const VideoSettings& settings);

// Parses "WxH" or "WxH@fps"; false if malformed.
bool ParseVideoSize(const std::string& text, VideoSettings& settings);

} // namespace vircam
