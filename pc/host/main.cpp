// VirCam console host (development/CI). Everything real lives in vircam::HostEngine; this wrapper
// parses command-line options and prints the engine's status as log lines.
//
//   vircam_host [--adb <adb.exe>] [--channel auto|adb|tether|wifi] [--tether-host <ip>]
//               [--wifi-host <phone-ip>] [--wifi-token <pairing-code>] [--serve <stopfile>]
//               [--no-camera] [--color <flags>]
//               [--video <WxH[@fps]>] [--bitrate <kbps>] [--mirror] [--orientation <auto|0|90|180|270>]
//               [--dump <file.h264>]
// Picture settings default to the saved ones (HKCU\Software\VirCam); the options above override and re-save them.
#include <cstdio>
#include <iostream>
#include <cstdlib>
#include <string>
#include <thread>

#include "core/settings.h"

#include "common/log.h"
#include "core/host_engine.h"

namespace {

using namespace vircam;

std::string ExpandEnv(const std::string& text) {
    char buffer[MAX_PATH] = {};
    if (ExpandEnvironmentStringsA(text.c_str(), buffer, MAX_PATH) > 0) {
        return buffer;
    }
    return text;
}

const char* StateName(HostStatus::State state) {
    switch (state) {
    case HostStatus::State::Starting: return "starting";
    case HostStatus::State::NoPhone: return "no phone";
    case HostStatus::State::Connecting: return "connecting";
    case HostStatus::State::Streaming: return "streaming";
    case HostStatus::State::Stopped: return "stopped";
    case HostStatus::State::Error: return "error";
    }
    return "?";
}

} // namespace

int main(int argc, char** argv) {
    HostOptions options;
    if (const char* local = std::getenv("LOCALAPPDATA")) {
        options.adbPath = std::string(local) + "\\Android\\Sdk\\platform-tools\\adb.exe";
    }
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        const std::string value = i + 1 < argc ? argv[i + 1] : "";
        if (argument == "--adb" && !value.empty()) {
            options.adbPath = value;
            ++i;
        } else if (argument == "--channel" && !value.empty()) {
            if (value == "auto") {
                options.transport = Transport::Auto;
            } else if (value == "adb") {
                options.transport = Transport::Adb;
            } else if (value == "tether") {
                options.transport = Transport::Tether;
            } else if (value == "wifi") {
                options.transport = Transport::Wifi;
            } else {
                fprintf(stderr, "vircam_host: --channel expects auto, adb, tether or wifi\n");
                return 1;
            }
            ++i;
        } else if (argument == "--tether-host" && !value.empty()) {
            options.tetherHost = value;
            ++i;
        } else if (argument == "--wifi-host" && !value.empty()) {
            options.wifiHost = value;
            ++i;
        } else if (argument == "--wifi-token" && !value.empty()) {
            options.wifiToken = value;
            ++i;
        } else if (argument == "--serve" && !value.empty()) {
            options.stopFile = value;
            ++i;
        } else if (argument == "--no-camera") {
            options.registerCamera = false;
        } else if (argument == "--color" && !value.empty()) {
            options.colorFlags = static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 0));
            ++i;
        } else if (argument == "--video" && !value.empty()) {
            if (!ParseVideoSize(value, options.video)) {
                fprintf(stderr, "vircam_host: --video expects <width>x<height>[@fps], e.g. 1280x720\n");
                return 1;
            }
            ++i;
        } else if (argument == "--bitrate" && !value.empty()) {
            options.video.bitrateKbps = static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 10));
            ++i;
        } else if (argument == "--mirror") {
            options.video.mirror = true;
        } else if (argument == "--orientation" && !value.empty()) {
            options.video.orientation = value == "auto" ? -1 : static_cast<int>(strtol(value.c_str(), nullptr, 10));
            if (options.video.orientation != -1 && (options.video.orientation < 0 || options.video.orientation > 270
                    || options.video.orientation % 90 != 0)) {
                fprintf(stderr, "vircam_host: --orientation expects auto, 0, 90, 180 or 270\n");
                return 1;
            }
            ++i;
        } else if (argument == "--dump" && !value.empty()) {
            options.dumpPath = value;
            ++i;
        } else {
            fprintf(stderr,
                    "usage: vircam_host [--adb <adb.exe>] [--channel auto|adb|tether|wifi] "
                    "[--tether-host <ip>] [--wifi-host <phone-ip>] [--wifi-token <pairing-code>] "
                    "[--serve <stopfile>] [--no-camera] [--color <flags>]\n");
            return 1;
        }
    }
    if (options.transport == Transport::Wifi && options.wifiToken.empty()) {
        fprintf(stderr,
                "vircam_host: --channel wifi requires --wifi-token <pairing-code> "
                "(--wifi-host <phone-ip> is optional; omit it to discover the phone on the same Wi-Fi)\n");
        return 1;
    }
    options.adbPath = ExpandEnv(options.adbPath);
    SaveSettings(options.video);

    std::string lastLine;
    HostEngine engine(options, [&](const HostStatus& s) {
        char line[512];
        if (s.state == HostStatus::State::Streaming) {
            const std::string facing = s.facing.empty() ? std::string() : " | " + s.facing + (s.mirror ? " mirrored" : "");
            const std::string channel = s.channel.empty() ? std::string() : " | via " + s.channel;
            snprintf(line, sizeof(line),
                     "streaming: %u fps, %.2f Mbps, %ux%u, consumers %u, capture->PC %d ms%s%s%s%s%s%s", s.fps, s.mbps,
                     s.width, s.height, s.consumers, s.latencyMs, s.device.empty() ? "" : " | ", s.device.c_str(),
                     s.encoder.empty() ? "" : " | ", s.encoder.c_str(), facing.c_str(), channel.c_str());
            Log("%s", line); // stats change every second, always print
            lastLine.clear();
        } else {
            std::string key = std::string(StateName(s.state)) + "|" + s.detail;
            if (key != lastLine) {
                lastLine = key;
                Log("%s%s%s%s", StateName(s.state), s.detail.empty() ? "" : ": ", s.detail.c_str(),
                    s.virtualCamera ? " [virtual camera OK]" : " [virtual camera NOT available]");
            }
        }
    }, {}, [](const std::string& line) {
        Log("%s", line.c_str()); // the engine's diagnostic lines, e.g. the phone's camera and orientation reports
    });

    // Lines typed on stdin are forwarded to the phone as control messages, e.g.
    //   {"cmd":"camera","facing":"front"}   or   {"cmd":"settings","width":1280,"height":720}
    std::thread console([&engine] {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!line.empty()) {
                Log("control: %s", line.c_str());
                engine.SendControl(line);
            }
        }
        Log("stdin closed");
    });
    console.detach();

    Log("VirCam host starting");
    engine.Run();
    Log("VirCam host exiting");
    return 0;
}
