// VirCam console host (development/CI). Everything real lives in vircam::HostEngine; this wrapper
// parses command-line options and prints the engine's status as log lines.
//
//   vircam_host [--adb <adb.exe>] [--apk <vircam.apk>] [--serve <stopfile>] [--no-camera] [--color <flags>]
#include <cstdio>
#include <cstdlib>
#include <string>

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
        } else if (argument == "--apk" && !value.empty()) {
            options.apkPath = value;
            ++i;
        } else if (argument == "--serve" && !value.empty()) {
            options.stopFile = value;
            ++i;
        } else if (argument == "--no-camera") {
            options.registerCamera = false;
        } else if (argument == "--install") {
            options.installAlways = true;
        } else if (argument == "--color" && !value.empty()) {
            options.colorFlags = static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 0));
            ++i;
        } else {
            fprintf(stderr,
                    "usage: vircam_host [--adb <adb.exe>] [--apk <vircam.apk>] [--install] [--serve <stopfile>] "
                    "[--no-camera] [--color <flags>]\n");
            return 1;
        }
    }
    options.adbPath = ExpandEnv(options.adbPath);

    std::string lastLine;
    HostEngine engine(options, [&](const HostStatus& s) {
        char line[512];
        if (s.state == HostStatus::State::Streaming) {
            const std::string facing = s.facing.empty() ? std::string() : " | " + s.facing;
            snprintf(line, sizeof(line),
                     "streaming: %u fps, %.2f Mbps, %ux%u, consumers %u, capture->PC %d ms%s%s%s%s%s", s.fps, s.mbps,
                     s.width, s.height, s.consumers, s.latencyMs, s.device.empty() ? "" : " | ", s.device.c_str(),
                     s.encoder.empty() ? "" : " | ", s.encoder.c_str(), facing.c_str());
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
    });

    Log("VirCam host starting");
    engine.Run();
    Log("VirCam host exiting");
    return 0;
}
