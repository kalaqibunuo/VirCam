#include "core/host_engine.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>

#include <windows.h>
#include <mfapi.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>

#include "common/source_clsid.h"
#include "core/adb.h"
#include "core/color_convert.h"
#include "core/h264_decoder_mf.h"
#include "core/h264_sps.h"
#include "core/lan.h"
#include "core/tether.h"

namespace vircam {
namespace {

using Microsoft::WRL::ComPtr;

constexpr const char* kAppPackage = "com.vircam.android";
constexpr const char* kAppComponent = "com.vircam.android/.MainActivity";
constexpr DWORD kFirstPacketTimeoutMs = 6000;  // camera start on the phone
constexpr DWORD kStreamTimeoutMs = 10000;      // no packet for this long: the phone stalled, reconnect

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

bool FindJsonBool(const std::string& json, const char* key, bool& value) {
    const std::string needle = std::string("\"") + key + "\":";
    size_t position = json.find(needle);
    if (position == std::string::npos) {
        return false;
    }
    position += needle.size();
    if (json.compare(position, 4, "true") == 0) {
        value = true;
        return true;
    }
    if (json.compare(position, 5, "false") == 0) {
        value = false;
        return true;
    }
    return false;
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

// Appends the H.264 access units to a file so the stream can be inspected with ffprobe & co.
class StreamDumper {
public:
    explicit StreamDumper(const std::string& path) {
        if (!path.empty()) {
            fopen_s(&file_, path.c_str(), "wb");
        }
    }
    ~StreamDumper() {
        if (file_) {
            fclose(file_);
        }
    }
    StreamDumper(const StreamDumper&) = delete;
    StreamDumper& operator=(const StreamDumper&) = delete;

    void Write(const Packet& packet) {
        if (file_) {
            fwrite(packet.payload.data(), 1, packet.payload.size(), file_);
        }
    }

private:
    FILE* file_ = nullptr;
};

} // namespace

HostEngine::HostEngine(HostOptions options, StatusCallback onStatus, PreviewCallback onPreview, LogCallback onLog)
    : options_(std::move(options)), onStatus_(std::move(onStatus)), onPreview_(std::move(onPreview)),
      onLog_(std::move(onLog)) {
    status_.state = HostStatus::State::Starting;
    video_ = options_.video;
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

void HostEngine::ConnectWifi(const std::string& host, const std::string& token) {
    std::lock_guard<std::mutex> lock(mutex_);
    options_.transport = Transport::Wifi;
    options_.wifiHost = host;
    options_.wifiToken = token;
    if (activeConnection_ != nullptr) {
        activeConnection_->Close(); // wakes StreamLoop so Run() retries with the new transport
    }
}

Transport HostEngine::TransportNow() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return options_.transport;
}

bool HostEngine::WifiConfigured() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !options_.wifiHost.empty() || !options_.wifiToken.empty();
}

std::string HostEngine::WifiHost() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return options_.wifiHost;
}

std::string HostEngine::WifiToken() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return options_.wifiToken;
}

void HostEngine::SwitchCamera(const std::string& facing) {
    std::lock_guard<std::mutex> lock(mutex_);
    commands_.push_back(std::string("{\"cmd\":\"camera\",\"facing\":\"") + (facing == "front" ? "front" : "back") + "\"}");
}

void HostEngine::SendControl(const std::string& json) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (json.find("\"settings\"") != std::string::npos) {
        // A settings choice is the PC's choice too, or the hello sync would undo it right away.
        VideoSettings parsed = video_;
        uint32_t number = 0;
        if (FindJsonNumber(json, "width", number)) parsed.width = number;
        if (FindJsonNumber(json, "height", number)) parsed.height = number;
        if (FindJsonNumber(json, "fps", number)) parsed.fps = number;
        if (FindJsonNumber(json, "bitrateKbps", number)) parsed.bitrateKbps = number;
        FindJsonBool(json, "mirror", parsed.mirror);
        if (FindJsonNumber(json, "orientation", number)) parsed.orientation = static_cast<int>(number);
        video_ = parsed;
    }
    commands_.push_back(json);
}

void HostEngine::ApplySettings(const VideoSettings& settings) {
    SaveSettings(settings);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        video_ = settings;
        commands_.push_back(SettingsCommand(settings));
    }
    // Readers that connect before the phone has switched are told the new format right away; the
    // virtual camera itself is re-registered by EnsureCameraFormat once no app has it open.
    hub_.SetFormat(settings.width, settings.height, settings.fps, options_.colorFlags);
}

bool HostEngine::RegisterCamera() {
    if (!options_.registerCamera) {
        return false;
    }
    if (camera_) {
        camera_->Remove();
        camera_.Reset();
    }
    ComPtr<IMFVirtualCamera> camera;
    HRESULT hr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_Session,
                                       MFVirtualCameraAccess_CurrentUser, options_.cameraName, kVirCamSourceClsidString,
                                       nullptr, 0, &camera);
    if (SUCCEEDED(hr)) {
        hr = camera->Start(nullptr);
    }
    if (FAILED(hr)) {
        UpdateStatus([](HostStatus& s) { s.virtualCamera = false; });
        return false;
    }
    frame_wire::Info info{};
    hub_.GetFormat(info);
    advertisedWidth_ = info.width;
    advertisedHeight_ = info.height;
    camera_ = camera;
    UpdateStatus([&](HostStatus& s) { s.virtualCamera = true; });
    return true;
}

void HostEngine::EnsureCameraFormat() {
    if (!options_.registerCamera || stop_) {
        return;
    }
    frame_wire::Info info{};
    hub_.GetFormat(info);
    if (!camera_ || (info.width == advertisedWidth_ && info.height == advertisedHeight_)) {
        waitingForConsumers_ = false;
        return;
    }
    if (hub_.ActiveCount() != 0) {
        // Removing the camera now would pull it from under the app that is using it; wait. (The
        // Frame Server keeps one idle source instance connected at all times, so only streams that
        // are actually running count.)
        if (!waitingForConsumers_) {
            waitingForConsumers_ = true;
            char text[160];
            snprintf(text, sizeof(text), "waiting for apps to close the camera before switching it to %ux%u", info.width,
                     info.height);
            UpdateStatus([&](HostStatus& s) { s.detail = text; });
        }
        return;
    }
    if (RegisterCamera()) {
        char text[96];
        snprintf(text, sizeof(text), "virtual camera now offers %ux%u", info.width, info.height);
        UpdateStatus([&](HostStatus& s) { s.detail = text; });
        waitingForConsumers_ = false;
    }
}

VideoSettings HostEngine::Settings() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return video_;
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

    {
        std::lock_guard<std::mutex> lock(mutex_);
        hub_.SetFormat(video_.width, video_.height, video_.fps, options_.colorFlags);
    }
    if (!hub_.Start()) {
        UpdateStatus([](HostStatus& s) {
            s.state = HostStatus::State::Error;
            s.detail = "cannot start the frame hub";
        });
        MFShutdown();
        CoUninitialize();
        return;
    }

    const bool registered = RegisterCamera();
    UpdateStatus([&](HostStatus& s) {
        s.virtualCamera = registered;
        s.detail = registered ? "virtual camera registered"
                              : "virtual camera not available (is vircam_source.dll registered?)";
    });

    Adb adb(options_.adbPath);
    adb.Run({"start-server"});

    H264Decoder decoder;
    std::string forwardedSerial; // the device the current adb forward belongs to
    int forwardedPort = -1;
    while (!ShouldStop()) {
        const Transport transport = TransportNow();
        bool adbTried = false;
        AdbAttempt adbOutcome = AdbAttempt::NoDevice;
        if (transport == Transport::Auto || transport == Transport::Adb) {
            adbOutcome = TryAdb(adb, decoder, forwardedSerial, forwardedPort);
            if (adbOutcome == AdbAttempt::Streamed) {
                continue;
            }
            adbTried = true;
            if (transport == Transport::Adb) {
                if (adbOutcome == AdbAttempt::NoDevice) {
                    UpdateStatus([](HostStatus& s) {
                        s.state = HostStatus::State::NoPhone;
                        s.channel.clear();
                        s.detail = "waiting for a phone with USB debugging authorized";
                        s.fps = 0;
                        s.mbps = 0;
                        s.latencyMs = -1;
                    });
                    EnsureCameraFormat();
                    Sleep(500);
                } else {
                    Sleep(1000);
                }
                continue;
            }
        }

        // Auto fallback (or tether-only): USB tethering exposes the phone as a network adapter on
        // the same cable, so the stream runs as plain TCP without adb or USB debugging.
        const bool tetherWanted = transport == Transport::Tether || transport == Transport::Auto;
        if (tetherWanted && TryTether(decoder)) {
            continue;
        }

        // Same-Wi-Fi transport: explicit address + pairing token (Auto only tries it when a host
        // was configured; it is the last fallback after adb and USB tethering).
        const bool wifiWanted = transport == Transport::Wifi
                || (transport == Transport::Auto && WifiConfigured());
        if (wifiWanted) {
            const std::string wifiHost = WifiHost();
            const std::string wifiToken = WifiToken();
            if (TryWifi(wifiHost, wifiToken, decoder)) {
                continue;
            }
        }

        if (!adbTried || adbOutcome == AdbAttempt::NoDevice) {
            // TryTether/TryWifi already published a status when their link is present/configured;
            // only report the generic waiting state when no path is up.
            bool statusPublished = false;
            if (tetherWanted) {
                statusPublished = options_.tetherHost.empty() ? HasTetherAdapter() : true;
            }
            if (!statusPublished && wifiWanted) {
                statusPublished = true;
            }
            if (!statusPublished) {
                UpdateStatus([&](HostStatus& s) {
                    s.state = HostStatus::State::NoPhone;
                    s.channel.clear();
                    s.detail = transport == Transport::Tether
                            ? "waiting for a phone with USB tethering enabled"
                            : "waiting for a phone (USB debugging authorized, or USB tethering enabled)";
                    s.fps = 0;
                    s.mbps = 0;
                    s.latencyMs = -1;
                });
                EnsureCameraFormat();
            }
        }
        Sleep(500);
    }

    if (forwardedPort >= 0) {
        adb.Run({"-s", forwardedSerial, "forward", "--remove", "tcp:" + std::to_string(forwardedPort)});
    }
    if (camera_) {
        camera_->Remove();
        camera_.Reset();
    }
    hub_.Stop();
    MFShutdown();
    CoUninitialize();
    UpdateStatus([](HostStatus& s) {
        s.state = HostStatus::State::Stopped;
        s.channel.clear();
        s.detail = "stopped";
        s.fps = 0;
        s.consumers = 0;
    });
}

HostEngine::AdbAttempt HostEngine::TryAdb(Adb& adb, H264Decoder& decoder, std::string& forwardedSerial,
                                          int& forwardedPort) {
    std::string serial;
    std::string model;
    for (const AdbDevice& device : adb.Devices()) {
        if (device.state == "device") {
            serial = device.serial;
            model = device.model;
        }
    }
    if (serial.empty()) {
        forwardedSerial.clear(); // adb drops the forwards with the device
        return AdbAttempt::NoDevice;
    }

    UpdateStatus([&](HostStatus& s) {
        s.state = HostStatus::State::Connecting;
        s.channel = "adb";
        s.device = model;
        s.detail = "preparing the phone app";
    });
    const std::string installed = adb.Run({"-s", serial, "shell", "pm", "path", kAppPackage});
    if (installed.find("package:") == std::string::npos) {
        UpdateStatus([](HostStatus& s) {
            s.channel.clear();
            s.detail = "phone app is not installed; install VirCam-Android.apk on the phone first";
        });
        return AdbAttempt::NotInstalled;
    }
    adb.Run({"-s", serial, "shell", "pm", "grant", kAppPackage, "android.permission.CAMERA"});
    // So the service's notification is visible from the very first run (Android 13+; harmless before).
    adb.Run({"-s", serial, "shell", "pm", "grant", kAppPackage, "android.permission.POST_NOTIFICATIONS"});
    // adb accepts the TCP side of a forward even when nothing listens on the phone. Launching the
    // activity brings the service up (and, on a locked phone, is what makes the start legal);
    // the connection attempt below then waits for the app to answer.
    adb.StartApp(serial, kAppComponent);

    if (forwardedSerial != serial || forwardedPort < 0) {
        forwardedPort = adb.Forward(serial, protocol::kSocketName);
        forwardedSerial = forwardedPort < 0 ? std::string() : serial;
    }
    if (forwardedPort < 0) {
        UpdateStatus([](HostStatus& s) { s.detail = "adb forward failed"; });
        return AdbAttempt::Failed;
    }

    // The app may still be starting: connect until it actually answers. adb accepts the TCP
    // side immediately and closes it again when nothing listens, so a connection only counts
    // once a packet has arrived.
    std::unique_ptr<PacketConnection> connection;
    Packet first;
    for (int attempt = 0; attempt < 15 && !ShouldStop(); ++attempt) {
        Socket socket;
        if (!socket.Connect("127.0.0.1", static_cast<uint16_t>(forwardedPort))) {
            Sleep(300);
            continue;
        }
        socket.SetReceiveTimeout(kFirstPacketTimeoutMs);
        auto candidate = std::make_unique<PacketConnection>(std::move(socket));
        if (candidate->Read(first)) {
            candidate->SetReceiveTimeout(kStreamTimeoutMs);
            connection = std::move(candidate);
            break;
        }
        Sleep(300);
    }
    if (!connection) {
        UpdateStatus([](HostStatus& s) { s.detail = "the phone app did not answer (is VirCam installed and the phone unlocked once?)"; });
        forwardedSerial.clear(); // make a fresh forward next time; the old one may be stale
        return AdbAttempt::Failed;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeConnection_ = connection.get();
    }
    UpdateStatus([&](HostStatus& s) {
        s.state = HostStatus::State::Connecting;
        s.channel = "adb";
        s.detail = "connected, waiting for the phone stream";
        s.fps = 0;
        s.mbps = 0;
        s.latencyMs = -1;
    });
    StreamLoop(*connection, decoder, std::move(first));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeConnection_ = nullptr;
    }
    connection->Close();
    decoder.Close();
    Sleep(300);
    return AdbAttempt::Streamed;
}

bool HostEngine::TryTether(H264Decoder& decoder) {
    std::vector<std::string> gateways;
    if (!options_.tetherHost.empty()) {
        gateways.push_back(options_.tetherHost);
    } else {
        gateways = FindTetherGateways();
    }
    if (gateways.empty()) {
        return false;
    }

    UpdateStatus([&](HostStatus& s) {
        s.state = HostStatus::State::Connecting;
        s.channel = "tether";
        s.device.clear();
        s.detail = "connecting over USB tethering";
        s.fps = 0;
        s.mbps = 0;
        s.latencyMs = -1;
    });

    std::unique_ptr<PacketConnection> connection;
    Packet first;
    for (const std::string& gateway : gateways) {
        for (int attempt = 0; attempt < 2 && !ShouldStop(); ++attempt) {
            Socket socket;
            if (!socket.Connect(gateway.c_str(), protocol::kTetherPort)) {
                break; // connection refused: the phone app is not listening yet
            }
            socket.SetReceiveTimeout(kFirstPacketTimeoutMs);
            auto candidate = std::make_unique<PacketConnection>(std::move(socket));
            if (candidate->Read(first)) {
                candidate->SetReceiveTimeout(kStreamTimeoutMs);
                connection = std::move(candidate);
                break;
            }
            Sleep(200);
        }
        if (connection) {
            break;
        }
    }
    if (!connection) {
        UpdateStatus([](HostStatus& s) {
            s.state = HostStatus::State::Connecting;
            s.channel = "tether";
            s.detail = "USB tethering detected; open the VirCam app on the phone";
            s.fps = 0;
            s.mbps = 0;
            s.latencyMs = -1;
        });
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeConnection_ = connection.get();
    }
    UpdateStatus([](HostStatus& s) {
        s.state = HostStatus::State::Connecting;
        s.channel = "tether";
        s.detail = "connected over USB tethering, waiting for the phone stream";
        s.fps = 0;
        s.mbps = 0;
        s.latencyMs = -1;
    });
    StreamLoop(*connection, decoder, std::move(first));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeConnection_ = nullptr;
    }
    connection->Close();
    decoder.Close();
    Sleep(300);
    return true;
}

bool HostEngine::TryWifi(const std::string& host, const std::string& token, H264Decoder& decoder) {
    if (token.empty()) {
        UpdateStatus([](HostStatus& s) {
            s.state = HostStatus::State::Connecting;
            s.channel = "wifi";
            s.device.clear();
            s.detail = "same-Wi-Fi connection needs the pairing code shown in the VirCam app";
            s.fps = 0;
            s.mbps = 0;
            s.latencyMs = -1;
        });
        return false;
    }

    std::vector<std::string> hosts;
    if (!host.empty()) {
        hosts.push_back(host);
    } else {
        UpdateStatus([](HostStatus& s) {
            s.state = HostStatus::State::Connecting;
            s.channel = "wifi";
            s.device.clear();
            s.detail = "searching for the phone on this Wi-Fi";
            s.fps = 0;
            s.mbps = 0;
            s.latencyMs = -1;
        });
        hosts = DiscoverWifiPhones(1200);
        if (hosts.empty()) {
            UpdateStatus([](HostStatus& s) {
                s.state = HostStatus::State::Connecting;
                s.channel = "wifi";
                s.detail = "no phone found on this Wi-Fi; enable same-Wi-Fi sharing in the VirCam app and keep it in the foreground";
                s.fps = 0;
                s.mbps = 0;
                s.latencyMs = -1;
            });
            return false;
        }
    }

    UpdateStatus([](HostStatus& s) {
        s.state = HostStatus::State::Connecting;
        s.channel = "wifi";
        s.device.clear();
        s.detail = "connecting over Wi-Fi";
        s.fps = 0;
        s.mbps = 0;
        s.latencyMs = -1;
    });

    std::unique_ptr<PacketConnection> connection;
    Packet first;
    bool authRejected = false;
    for (const std::string& candidateHost : hosts) {
        for (int attempt = 0; attempt < 2 && !ShouldStop(); ++attempt) {
            Socket socket;
            if (!socket.Connect(candidateHost.c_str(), protocol::kWifiPort)) {
                Sleep(300);
                continue;
            }
            auto candidate = std::make_unique<PacketConnection>(std::move(socket));
            const std::string auth = "{\"cmd\":\"auth\",\"token\":\"" + token + "\"}";
            candidate->Write(protocol::PacketType::Control, auth.data(), static_cast<uint32_t>(auth.size()));
            candidate->SetReceiveTimeout(kFirstPacketTimeoutMs);
            if (candidate->Read(first)) {
                if (first.type == protocol::PacketType::Control) {
                    const std::string text(reinterpret_cast<const char*>(first.payload.data()), first.payload.size());
                    if (text.find("\"event\":\"auth\"") != std::string::npos && text.find("false") != std::string::npos) {
                        authRejected = true;
                        break;
                    }
                }
                candidate->SetReceiveTimeout(kStreamTimeoutMs);
                connection = std::move(candidate);
                break;
            }
            Sleep(300);
        }
        if (connection || authRejected) {
            break;
        }
    }
    if (!connection) {
        UpdateStatus([&](HostStatus& s) {
            s.state = HostStatus::State::Connecting;
            s.channel = "wifi";
            s.detail = authRejected
                    ? "Wi-Fi pairing code rejected; check the code shown in the VirCam app"
                    : "no answer over Wi-Fi; enable same-Wi-Fi sharing in the VirCam app (and keep it in the foreground)";
            s.fps = 0;
            s.mbps = 0;
            s.latencyMs = -1;
        });
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeConnection_ = connection.get();
    }
    UpdateStatus([](HostStatus& s) {
        s.state = HostStatus::State::Connecting;
        s.channel = "wifi";
        s.device.clear();
        s.detail = "connected over Wi-Fi, waiting for the phone stream";
        s.fps = 0;
        s.mbps = 0;
        s.latencyMs = -1;
    });
    StreamLoop(*connection, decoder, std::move(first));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeConnection_ = nullptr;
    }
    connection->Close();
    decoder.Close();
    Sleep(300);
    return true;
}

void HostEngine::StreamLoop(PacketConnection& connection, H264Decoder& decoder, Packet first) {
    Packet packet;
    bool haveFirst = true;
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
    uint32_t helloColorFlags = options_.colorFlags; // what the phone says it encodes (hello)
    uint32_t colorFlags = options_.colorFlags;      // what the bitstream says, else the hello
    bool decoderOpen = false;
    int64_t reportAt = NowUs();
    int64_t pingAt = NowUs();
    std::vector<uint8_t> bgra;
    StreamDumper dumper(options_.dumpPath);

    while (!ShouldStop()) {
        if (haveFirst) {
            packet = std::move(first);
            haveFirst = false;
        } else if (!connection.Read(packet)) {
            return; // the phone went away, the stream stalled or the peer sent garbage
        }
        const int64_t now = NowUs();
        switch (packet.type) {
        case protocol::PacketType::VideoConfig:
        case protocol::PacketType::VideoFrame: {
            dumper.Write(packet);
            if (packet.type == protocol::PacketType::VideoConfig) {
                // The parameter sets are the authority on colour coding; the phone's own report is
                // only consulted when the stream carries no VUI.
                SpsColorInfo sps = ParseSpsColorInfo(packet.payload.data(), packet.payload.size());
                uint32_t flags = ColorFlagsFromSps(sps, helloColorFlags);
                if (sps.valid && flags != colorFlags) {
                    colorFlags = flags;
                    hub_.SetFormat(expectedWidth, expectedHeight, expectedFps, colorFlags);
                }
            }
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
                               static_cast<int>(image.height), bgra.data(), static_cast<int>(image.width) * 4, colorFlags);
                    onPreview_(bgra.data(), static_cast<int>(image.width), static_cast<int>(image.height));
                }
                HubFrame frame;
                frame.header.width = image.width;
                frame.header.height = image.height;
                frame.header.colorFlags = colorFlags;
                frame.header.timestamp100ns = MFGetSystemTime();
                frame.fps = expectedFps ? expectedFps : 30;
                frame.header.duration100ns = 10'000'000 / frame.fps;
                frame.nv12 = std::move(image.nv12);
                hub_.Publish(std::move(frame));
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
                // The phone reports how it asked its encoder to code colour; the SPS VUI overrides it.
                FindJsonNumber(text, "colorFlags", helloColorFlags);
                colorFlags = helloColorFlags;
                std::string encoder;
                std::string facing;
                bool mirror = false;
                uint32_t orientation = 0xFFFFFFFFu;
                uint32_t bitrateKbps = 0;
                bool bitrateReported = false;
                FindJsonString(text, "encoder", encoder);
                FindJsonString(text, "facing", facing);
                FindJsonBool(text, "mirror", mirror);
                FindJsonNumber(text, "orientation", orientation);
                bitrateReported = FindJsonNumber(text, "bitrateKbps", bitrateKbps);
                // Both sides remember the settings; only when they disagree does the PC's choice
                // need to go out (the phone then restarts its encoder).
                bool differs = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    const int reportedOrientation = orientation == 0xFFFFFFFFu ? -1 : static_cast<int>(orientation);
                    differs = video_.width != expectedWidth || video_.height != expectedHeight || video_.fps != expectedFps
                            || video_.mirror != mirror || video_.orientation != reportedOrientation
                            || (bitrateReported && video_.bitrateKbps != bitrateKbps);
                    if (differs) {
                        commands_.push_back(SettingsCommand(video_));
                    }
                }
                if (expectedWidth != previousWidth || expectedHeight != previousHeight) {
                    if (decoderOpen) {
                        decoder.Close(); // the camera changed its picture size
                        decoderOpen = false;
                    }
                    hub_.SetFormat(expectedWidth, expectedHeight, expectedFps, colorFlags);
                }
                UpdateStatus([&](HostStatus& s) {
                    s.encoder = encoder;
                    s.facing = facing;
                    s.mirror = mirror;
                    s.width = expectedWidth;
                    s.height = expectedHeight;
                });
            } else if (text.find("\"event\":\"log\"") != std::string::npos) {
                // Phone-side diagnostics (camera transform, device orientation): logcat is not readable on every phone.
                std::string line;
                if (onLog_ && FindJsonString(text, "text", line)) {
                    onLog_("phone: " + line);
                }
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
            EnsureCameraFormat();
            const uint32_t consumers = hub_.ActiveCount();
            const int64_t latencyUs = lastLatencyUs >= 0 ? lastLatencyUs : wireLatencyUs;
            UpdateStatus([&](HostStatus& s) {
                s.state = HostStatus::State::Streaming;
                if (!waitingForConsumers_) {
                    s.detail.clear();
                }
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
