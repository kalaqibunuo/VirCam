#include "core/settings.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>

namespace vircam {
namespace {

constexpr const wchar_t* kRegKey = L"Software\\VirCam";

uint32_t ReadDword(HKEY key, const wchar_t* name, uint32_t fallback) {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegQueryValueExW(key, name, nullptr, nullptr, reinterpret_cast<LPBYTE>(&value), &size) == ERROR_SUCCESS) {
        return value;
    }
    return fallback;
}

void WriteDword(HKEY key, const wchar_t* name, uint32_t value) {
    RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
}

std::string Number(uint32_t value) {
    char text[16];
    snprintf(text, sizeof(text), "%u", value);
    return text;
}

} // namespace

VideoSettings LoadSettings() {
    VideoSettings settings;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return settings;
    }
    settings.width = ReadDword(key, L"VideoWidth", settings.width);
    settings.height = ReadDword(key, L"VideoHeight", settings.height);
    settings.fps = ReadDword(key, L"VideoFps", settings.fps);
    settings.bitrateKbps = ReadDword(key, L"BitrateKbps", settings.bitrateKbps);
    settings.mirror = ReadDword(key, L"Mirror", 0) != 0;
    settings.orientation = static_cast<int>(ReadDword(key, L"Orientation", 0xFFFFFFFFu));
    RegCloseKey(key);
    // Landscape only: the Frame Server's DirectShow bridge garbles portrait picture sizes.
    if (settings.width < 176 || settings.width > 3840 || settings.height < 144 || settings.height > 2160
            || settings.width < settings.height) {
        settings.width = 1920;
        settings.height = 1080;
    }
    if (settings.fps < 5 || settings.fps > 240) {
        settings.fps = 30;
    }
    if (settings.orientation != -1) {
        settings.orientation = ((settings.orientation % 360) + 360) % 360 / 90 * 90;
    }
    return settings;
}

void SaveSettings(const VideoSettings& settings) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    WriteDword(key, L"VideoWidth", settings.width);
    WriteDword(key, L"VideoHeight", settings.height);
    WriteDword(key, L"VideoFps", settings.fps);
    WriteDword(key, L"BitrateKbps", settings.bitrateKbps);
    WriteDword(key, L"Mirror", settings.mirror ? 1 : 0);
    WriteDword(key, L"Orientation", settings.orientation < 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(settings.orientation));
    RegCloseKey(key);
}

std::string SettingsCommand(const VideoSettings& s) {
    std::string json = "{\"cmd\":\"settings\",\"width\":" + Number(s.width) + ",\"height\":" + Number(s.height)
            + ",\"fps\":" + Number(s.fps) + ",\"bitrateKbps\":" + Number(s.bitrateKbps)
            + ",\"mirror\":" + (s.mirror ? "true" : "false") + ",\"orientation\":"
            + (s.orientation < 0 ? std::string("\"auto\"") : Number(static_cast<uint32_t>(s.orientation))) + "}";
    return json;
}

bool ParseVideoSize(const std::string& text, VideoSettings& settings) {
    unsigned long width = 0;
    unsigned long height = 0;
    int consumed = 0;
    if (sscanf_s(text.c_str(), "%lux%lu%n", &width, &height, &consumed) != 2 || width < 176 || width > 3840
            || height < 144 || height > 2160 || width < height) {
        return false;
    }
    unsigned long fps = settings.fps;
    std::string rest = text.substr(static_cast<size_t>(consumed));
    if (!rest.empty()) {
        if (rest[0] != '@' || sscanf_s(rest.c_str(), "@%lu", &fps) != 1 || fps < 5 || fps > 240) {
            return false;
        }
    }
    settings.width = static_cast<uint32_t>(width);
    settings.height = static_cast<uint32_t>(height);
    settings.fps = static_cast<uint32_t>(fps);
    return true;
}

} // namespace vircam
