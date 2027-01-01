#include "core/host_engine.h"

#include <chrono>
#include <cstring>

#include <windows.h>
#include <mfapi.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>

#include "common/source_clsid.h"
#include "core/adb.h"
#include "core/color_convert.h"
#include "core/frame_hub.h"
#include "core/h264_decoder_mf.h"

namespace vircam {
namespace {

using Microsoft::WRL::ComPtr;

constexpr const char* kAppPackage = "com.vircam.android";
constexpr const char* kAppComponent = "com.vircam.android/.MainActivity";

int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool FileExists(const std::string& path) {
    return !path.empty() && GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Reads `"key":<number>` from a small flat JSON object (the phone's hello message).
bool FindJsonNumber(const std::string& json, const char* key, uint32_t& value) {
    const std::string needle = std::string("\"") + key + "\":";
    size_t position = json.find(needle);
    if (position == std::string::npos) {
        return false;
    }
    position += needle.size();
    while (position < json.size() && json[position] == ' ') {
        ++position;
    }
    char* end = nullptr;
    unsigned long parsed = strtoul(json.c_str() + position, &end, 10);
    if (end == json.c_str() + position) {
        return false;
    }
    value = static_cast<uint32_t>(parsed);
    return true;
}

bool FindJsonString(const std::string& json, const char* key, std::string& value) {
    const std::string needle = std::string("\"") + key + "\":";
    size_t position = json.find(needle);
    if (position == std::string::npos) {
        return false;
    }
    position += needle.size();
    while (position < json.size() && json[position] == ' ') {
        ++position;
    }
    if (position >= json.size() || json[position] != '"') {
        return false;
    }
    ++position;
    size_t end = json.find('"', position);
    if (end == std::string::npos) {
        return false;
    }
    value = json.substr(position, end - position);
    return true;
}

} // namespace

HostEngine::HostEngine(HostOptions options, StatusCallback onStatus, PreviewCallback onPreview)
    : options_(std::move(options)), onStatus_(std::move(onStatus)), onPreview_(std::move(onPreview)) {
    status_.state = HostStatus::State::Starting;
}

HostEngine::~HostEngine() {
    RequestStop();
}

void HostEngine::RequestStop() {
    stop_ = true;
    std::lock_guard<std::mutex> lock(mutex_);
    if (activeConnection_ != nullptr) {
        activeConnection_->Close(); // unblocks StreamLoop::Read
    }
}

void HostEngine::Reconnect() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (activeConnection_ != nullptr) {
        activeConnection_->Close();
    }
}

void HostEngine::SwitchCamera(const std::string& facing) {
    std::lock_guard<std::mutex> lock(mutex_);
    commands_.push_back(std::string("{\"cmd\":\"camera\",\"facing\":\"") + (facing == "front" ? "front" : "back") + "\"}");
}

HostStatus HostEngine::Status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void HostEngine::UpdateStatus(const std::function<void(HostStatus&)>& mutate) {
    HostStatus copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        mutate(status_);
        copy = status_;
    }
    if (onStatus_) {
        onStatus_(copy);
    }
}

bool HostEngine::ShouldStop() const {
    return stop_ || FileExists(options_.stopFile);
}

void HostEngine::Run() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
    MFStartup(MF_VERSION);

    FrameHub hub;
    if (!hub.Start()) {
        UpdateStatus([](HostStatus& s) {
            s.state = HostStatus::State::Error;
            s.detail = "cannot start the frame hub";
        });
        MFShutdown();
        CoUninitialize();
        return;
    }

    ComPtr<IMFVirtualCamera> camera;
    HRESULT cameraHr = S_OK;
    if (options_.registerCamera) {
        cameraHr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_Session,
                                         MFVirtualCameraAccess_CurrentUser, options_.cameraName, kVirCamSourceClsidString,
                                         nullptr, 0, &camera);
        if (SUCCEEDED(cameraHr)) {
            cameraHr = camera->Start(nullptr);
        }
    }
    UpdateStatus([&](HostStatus& s) {
        s.virtualCamera = options_.registerCamera && SUCCEEDED(cameraHr);
        s.detail = s.virtualCamera ? "virtual camera registered" : "virtual camera not available (is vircam_source.dll registered?)";
    });

    Adb adb(options_.adbPath);
    adb.Run({"start-server"});

    H264Decoder decoder;
    while (!ShouldStop()) {
        std::string serial;
        std::string model;
        for (const AdbDevice& device : adb.Devices()) {
            if (device.state == "device") {
                serial = device.serial;
                model = device.model;
            }
        }
        if (serial.empty()) {
            UpdateStatus([](HostStatus& s) {
                s.state = HostStatus::State::NoPhone;
                s.detail = "waiting for a phone with USB debugging authorized";
                s.fps = 0;
                s.mbps = 0;
                s.latencyMs = -1;
            });
            Sleep(500);
            continue;
        }

        UpdateStatus([&](HostStatus& s) {
            s.state = HostStatus::State::Connecting;
            s.device = model;
            s.detail = "preparing the phone app";
        });
        const std::string installed = adb.Run({"-s", serial, "shell", "pm", "path", kAppPackage});
        const bool missing = installed.find("package:") == std::string::npos;
        if (!options_.apkPath.empty() && FileExists(options_.apkPath) && (missing || options_.installAlways)) {
            UpdateStatus([&](HostStatus& s) { s.detail = "installing the phone app"; });
            adb.Install(serial, options_.apkPath);
        }
        adb.Run({"-s", serial, "shell", "pm", "grant", kAppPackage, "android.permission.CAMERA"});
        // adb accepts the TCP side of a forward even when nothing listens on the phone, so make sure
        // the app is in the foreground before connecting (its camera only runs while it is).
        adb.StartApp(serial, kAppComponent);

        const int port = adb.Forward(serial, protocol::kSocketName);
        if (port < 0) {
            UpdateStatus([](HostStatus& s) { s.detail = "adb forward failed"; });
            Sleep(1000);
            continue;
        }

        Socket socket;
        if (!socket.Connect("127.0.0.1", static_cast<uint16_t>(port))) {
            UpdateStatus([](HostStatus& s) { s.detail = "cannot connect to the forwarded port"; });
            Sleep(1000);
            continue;
        }
        PacketConnection connection(std::move(socket));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            activeConnection_ = &connection;
        }
        UpdateStatus([&](HostStatus& s) {
            s.state = HostStatus::State::Connecting;
            s.detail = "connected, waiting for the phone stream";
            s.fps = 0;
            s.mbps = 0;
            s.latencyMs = -1;
        });

        StreamLoop(connection, decoder, hub);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            activeConnection_ = nullptr;
        }
        connection.Close();
        decoder.Close();
        Sleep(300);
    }

    if (camera) {
        camera->Remove();
        camera.Reset();
    }
    hub.Stop();
    MFShutdown();
    CoUninitialize();
    UpdateStatus([](HostStatus& s) {
        s.state = HostStatus::State::Stopped;
        s.detail = "stopped";
        s.fps = 0;
        s.consumers = 0;
    });
}

void HostEngine::StreamLoop(PacketConnection& connection, H264Decoder& decoder, FrameHub& hub) {
    Packet packet;
    uint32_t frames = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t bytes = 0;
    double clockOffsetUs = 0; // phone clock - PC clock, estimated from Ping/Pong round trips
    bool haveClockOffset = false;
    bool helloReceived = false;
    int64_t lastLatencyUs = -1; // capture -> decoded on the PC
    int64_t wireLatencyUs = -1; // capture -> packet received
    uint32_t expectedWidth = 0; // from the phone's hello
    uint32_t expectedHeight = 0;
    uint32_t expectedFps = 0;
    bool decoderOpen = false;
    int64_t reportAt = NowUs();
    int64_t pingAt = NowUs();
    std::vector<uint8_t> bgra;

    // Ask for an IDR frame right away so the picture appears without waiting for the next GOP.
    const char* keyframe = "{\"cmd\":\"keyframe\"}";
    connection.Write(protocol::PacketType::Control, keyframe, static_cast<uint32_t>(strlen(keyframe)));

    while (!ShouldStop()) {
        if (!connection.Read(packet)) {
            return;
        }
        const int64_t now = NowUs();
        switch (packet.type) {
        case protocol::PacketType::VideoConfig:
        case protocol::PacketType::VideoFrame: {
            if (haveClockOffset && packet.type == protocol::PacketType::VideoFrame) {
                wireLatencyUs = now - (packet.timestampUs - static_cast<int64_t>(clockOffsetUs));
            }
            std::vector<DecodedFrame> decoded;
            if (!decoderOpen) {
                // Opened once the phone announced its picture size so the decoder can trim the padding.
                HRESULT openHr = decoder.Open(expectedWidth, expectedHeight, expectedFps);
                if (FAILED(openHr)) {
                    UpdateStatus([&](HostStatus& s) {
                        char text[64];
                        snprintf(text, sizeof(text), "cannot open the H.264 decoder (0x%08X)", openHr);
                        s.detail = text;
                    });
                    return;
                }
                decoderOpen = true;
            }
            HRESULT decodeHr =
                decoder.Decode(packet.payload.data(), packet.payload.size(), packet.timestampUs * 10, decoded);
            if (FAILED(decodeHr)) {
                UpdateStatus([&](HostStatus& s) {
                    char text[64];
                    snprintf(text, sizeof(text), "H.264 decode failed (0x%08X), reconnecting", decodeHr);
                    s.detail = text;
                });
                return;
            }
            for (DecodedFrame& image : decoded) {
                if (previewEnabled_ && onPreview_) {
                    bgra.resize(static_cast<size_t>(image.width) * image.height * 4);
                    Nv12ToBgra(image.nv12.data(), static_cast<int>(image.width), static_cast<int>(image.width),
                               static_cast<int>(image.height), bgra.data(), static_cast<int>(image.width) * 4,
                               options_.colorFlags);
                    onPreview_(bgra.data(), static_cast<int>(image.width), static_cast<int>(image.height));
                }
                HubFrame frame;
                frame.header.width = image.width;
                frame.header.height = image.height;
                frame.header.colorFlags = options_.colorFlags;
                frame.header.timestamp100ns = MFGetSystemTime();
                frame.header.duration100ns = 333333;
                frame.nv12 = std::move(image.nv12);
                hub.Publish(std::move(frame));
                frames++;
                width = image.width;
                height = image.height;
                if (haveClockOffset) {
                    lastLatencyUs = now - (image.timestamp100ns / 10 - static_cast<int64_t>(clockOffsetUs));
                }
            }
            bytes += packet.payload.size();
            break;
        }
        case protocol::PacketType::Control: {
            const std::string text(reinterpret_cast<const char*>(packet.payload.data()), packet.payload.size());
            if (text.find("\"hello\"") != std::string::npos) {
                helloReceived = true;
                uint32_t previousWidth = expectedWidth;
                uint32_t previousHeight = expectedHeight;
                FindJsonNumber(text, "width", expectedWidth);
                FindJsonNumber(text, "height", expectedHeight);
                FindJsonNumber(text, "fps", expectedFps);
                std::string encoder;
                std::string facing;
                FindJsonString(text, "encoder", encoder);
                FindJsonString(text, "facing", facing);
                if (expectedWidth != previousWidth || expectedHeight != previousHeight) {
                    if (decoderOpen) {
                        decoder.Close(); // the camera changed its picture size
                        decoderOpen = false;
                    }
                }
                UpdateStatus([&](HostStatus& s) {
                    s.encoder = encoder;
                    s.facing = facing;
                    s.width = expectedWidth;
                    s.height = expectedHeight;
                });
            }
            break;
        }
        case protocol::PacketType::Pong: {
            int64_t sentUs = 0;
            if (packet.payload.size() == sizeof(sentUs)) {
                memcpy(&sentUs, packet.payload.data(), sizeof(sentUs));
                clockOffsetUs = static_cast<double>(packet.timestampUs) - static_cast<double>(sentUs + NowUs()) / 2.0;
                haveClockOffset = true;
            }
            break;
        }
        default:
            break;
        }

        if (helloReceived) {
            std::vector<std::string> pending;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                pending.swap(commands_);
            }
            for (const std::string& command : pending) {
                connection.Write(protocol::PacketType::Control, command.data(), static_cast<uint32_t>(command.size()));
            }
        }

        if (now - pingAt >= 1000000) {
            int64_t stamp = NowUs();
            connection.Write(protocol::PacketType::Ping, &stamp, sizeof(stamp), stamp);
            pingAt = now;
        }
        if (now - reportAt >= 1000000) {
            const uint32_t consumers = hub.ActiveCount();
            const int64_t latencyUs = lastLatencyUs >= 0 ? lastLatencyUs : wireLatencyUs;
            UpdateStatus([&](HostStatus& s) {
                s.state = HostStatus::State::Streaming;
                s.detail.clear();
                s.width = width;
                s.height = height;
                s.fps = frames;
                s.mbps = bytes * 8.0 / 1e6;
                s.latencyMs = latencyUs >= 0 ? static_cast<int>(latencyUs / 1000) : -1;
                s.consumers = consumers;
            });
            frames = 0;
            bytes = 0;
            reportAt = now;
        }
    }
}

} // namespace vircam
