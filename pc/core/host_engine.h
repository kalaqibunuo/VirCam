#pragma once
#include <atomic>
#include <functional>
#include <mutex>
#include <wrl/client.h>
#include <string>
#include <vector>

#include "common/frame_wire.h"
#include "core/frame_hub.h"
#include "core/settings.h"
#include "core/socket.h"

struct IMFVirtualCamera;

namespace vircam {

class Adb;
class H264Decoder;

// How the PC reaches the phone:
//   Auto   - adb tunnel when a USB-debugging-authorized phone is available, otherwise USB tethering
//            (or same-Wi-Fi when --wifi-host is configured)
//   Adb    - only `adb forward` (needs USB debugging)
//   Tether - only USB tethering (phone network sharing over the USB cable, plain TCP, no adb)
//   Wifi   - only same-Wi-Fi LAN (TCP to the phone's Wi-Fi address, needs wifiHost + wifiToken)
enum class Transport { Auto, Adb, Tether, Wifi };

struct HostOptions {
    std::string adbPath = "adb.exe";
    std::string stopFile;             // optional (console/dev): stop when this file exists
    std::string dumpPath;             // optional (console/dev): write the received H.264 stream here
    Transport transport = Transport::Auto;
    std::string tetherHost;           // optional: fixed phone address for the tether transport (dev/testing)
    std::string wifiHost;             // phone's Wi-Fi IPv4 address (same-Wi-Fi transport)
    std::string wifiToken;            // pairing code shown in the phone app (same-Wi-Fi transport)
    bool registerCamera = true;       // create the MF virtual camera for this session
    uint32_t colorFlags = frame_wire::kColorFullRange; // fallback when the phone does not report its colour coding
    VideoSettings video;              // initial picture settings (normally from LoadSettings)
    const wchar_t* cameraName = L"VirCam";
};

struct HostStatus {
    enum class State { Starting, NoPhone, Connecting, Streaming, Stopped, Error };
    State state = State::Starting;
    std::string detail;       // human-readable, e.g. "waiting for a phone with USB debugging authorized"
    std::string channel;      // "adb", "tether" or "wifi" while connecting/streaming, empty when idle
    std::string device;       // e.g. "vivo V2352A"
    std::string encoder;      // the phone's encoder name
    std::string facing;       // "back" or "front" as reported by the phone
    bool virtualCamera = false; // the MF virtual camera is registered and started
    bool mirror = false;      // the phone mirrors the picture
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;         // measured
    double mbps = 0;
    int latencyMs = -1;       // phone capture -> decoded on the PC
    uint32_t consumers = 0;   // consumers currently reading the virtual camera
};

// The engine behind both hosts (console vircam_host and the tray app):
//   1. starts the frame hub (named pipe) that serves frames to the MF media source,
//   2. registers the virtual camera with MFCreateVirtualCamera (session lifetime, current user),
//   3. drives adb (launch the phone app, forward the socket) or, when adb is unavailable and the
//      user enabled USB tethering, connects directly to the phone's TCP port on that link,
//   4. decodes the phone's H.264 and publishes NV12 frames (+ optional BGRA preview frames).
// Run() blocks; call it on a worker thread.
class HostEngine {
public:
    using StatusCallback = std::function<void(const HostStatus&)>;
    using PreviewCallback = std::function<void(const uint8_t* bgra, int width, int height)>;
    using LogCallback = std::function<void(const std::string& line)>;

    HostEngine(HostOptions options, StatusCallback onStatus, PreviewCallback onPreview = {}, LogCallback onLog = {});
    ~HostEngine();
    HostEngine(const HostEngine&) = delete;
    HostEngine& operator=(const HostEngine&) = delete;

    void Run();
    void RequestStop();
    void Reconnect();                             // drop the current connection and connect again
    void SwitchCamera(const std::string& facing); // "front" or "back"
    void SendControl(const std::string& json);     // queues any control message for the phone (console/testing)
    // Switches to the same-Wi-Fi transport with these credentials and reconnects immediately.
    // Kept in memory only (never persisted); pass empty strings to clear.
    void ConnectWifi(const std::string& host, const std::string& token);
    // Changes the picture settings: remembered (registry), sent to the phone, applied at the next connection.
    void ApplySettings(const VideoSettings& settings);
    VideoSettings Settings() const;
    void SetPreviewEnabled(bool enabled) { previewEnabled_ = enabled && onPreview_ != nullptr; }
    HostStatus Status() const;

private:
    enum class AdbAttempt { Streamed, NoDevice, NotInstalled, Failed };
    void UpdateStatus(const std::function<void(HostStatus&)>& mutate);
    bool ShouldStop() const;
    // One full attempt over the adb tunnel: find the phone, start the app, forward the socket,
    // connect and stream until the connection ends. Streamed means a session ran (try again).
    AdbAttempt TryAdb(Adb& adb, H264Decoder& decoder, std::string& forwardedSerial, int& forwardedPort);
    // One attempt over the USB tethering link (plain TCP to the phone's tether address). Returns true
    // when a session ran. Leaves a "Connecting" status with channel "tether" when the adapter is up
    // but the phone app is not answering.
    bool TryTether(H264Decoder& decoder);
    // One attempt over the same-Wi-Fi link (TCP to host:kWifiPort, auth control packet first).
    // Leaves a "Connecting" status with channel "wifi" on failure (detail says why).
    bool TryWifi(const std::string& host, const std::string& token, H264Decoder& decoder);
    Transport TransportNow() const;
    bool WifiConfigured() const;
    std::string WifiHost() const;
    std::string WifiToken() const;
    void StreamLoop(PacketConnection& connection, H264Decoder& decoder, Packet first);
    // Creates (or re-creates) the virtual camera so apps are offered the stream's current picture size.
    bool RegisterCamera();
    // Re-registers the virtual camera when its advertised size no longer matches the stream and no
    // app has the camera open; call periodically. The Frame Server fixes a virtual camera's format
    // list when the camera is registered, so this is what makes a resolution change reach apps.
    void EnsureCameraFormat();

    HostOptions options_;
    StatusCallback onStatus_;
    PreviewCallback onPreview_;
    LogCallback onLog_;                        // diagnostic lines (e.g. the phone's camera/orientation reports)
    std::atomic<bool> stop_{false};
    std::atomic<bool> previewEnabled_{false};

    mutable std::mutex mutex_;
    HostStatus status_;
    VideoSettings video_;
    std::vector<std::string> commands_;        // queued control messages for the phone
    PacketConnection* activeConnection_ = nullptr;
    Microsoft::WRL::ComPtr<IMFVirtualCamera> camera_;
    uint32_t advertisedWidth_ = 0;            // picture size the registered virtual camera offers
    uint32_t advertisedHeight_ = 0;
    bool waitingForConsumers_ = false;        // a re-registration is pending until apps close the camera

    FrameHub hub_;                             // serves frames to the MF media source
};

} // namespace vircam
