#pragma once
#include <string>
#include <vector>

namespace vircam {

struct AdbDevice {
    std::string serial;
    std::string state; // "device", "unauthorized", "offline", ...
    std::string model;
};

// Minimal wrapper around the adb command line tool (bundled with the app later).
class Adb {
public:
    explicit Adb(std::string adbPath) : adbPath_(std::move(adbPath)) {}

    // Runs adb with the arguments; returns stdout and stderr merged, empty on failure or timeout.
    std::string Run(const std::vector<std::string>& args, int timeoutMs = 20000) const;
    std::vector<AdbDevice> Devices() const;

    bool Install(const std::string& serial, const std::string& apkPath) const;
    bool StartApp(const std::string& serial, const std::string& component) const;
    // Creates `adb forward tcp:0 localabstract:<socket>`; returns the chosen port or -1.
    int Forward(const std::string& serial, const std::string& socketName) const;

private:
    std::string adbPath_;
};

} // namespace vircam
