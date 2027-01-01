#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include "common/frame_wire.h"

namespace vircam {

struct HubFrame {
    frame_wire::Frame header{};
    uint32_t fps = 30;   // stream rate the host negotiated with the phone
    std::vector<uint8_t> nv12;
};

// Named-pipe server that hands the newest frame to every connected reader (the MF media source
// instances living in the Frame Server service and in reader apps). Readers get the latest frame,
// so a slow reader never delays the others or the pipeline.
class FrameHub {
public:
    FrameHub() = default;
    ~FrameHub();
    FrameHub(const FrameHub&) = delete;
    FrameHub& operator=(const FrameHub&) = delete;

    static std::wstring DefaultPipeName() { return L"\\\\.\\pipe\\vircam_frames_v1"; }

    bool Start(const std::wstring& pipeName = DefaultPipeName());
    void Stop();
    void Publish(HubFrame&& frame);

    // What readers are told before the first frame arrives (the format the host asked the phone for).
    void SetFormat(uint32_t width, uint32_t height, uint32_t fps, uint32_t colorFlags = 0);
    // The format readers are currently told: the live stream's once frames flow, else the configured one.
    void GetFormat(frame_wire::Info& info);

    uint32_t ClientCount() const;
    uint32_t ActiveCount() const; // readers whose stream is running, i.e. a consumer is capturing
    uint32_t Fps() const { return fps_.load(); }

private:
    struct Client {
        uint64_t id = 0;
        std::thread thread;
        bool active = false;
    };

    void ServerMain();
    void ClientMain(HANDLE pipe, uint64_t id);
    void Forget(uint64_t id);
    frame_wire::Info CurrentInfoLocked(); // mutex_ held

    std::wstring pipeName_;
    std::thread server_;
    HANDLE stopEvent_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<uint32_t> fps_{0};

    mutable std::mutex mutex_;
    std::condition_variable signal_;
    std::shared_ptr<const HubFrame> latest_;
    frame_wire::Info configured_{};
    uint64_t version_ = 0;
    std::vector<std::unique_ptr<Client>> clients_;
    uint64_t nextClientId_ = 1;
};

} // namespace vircam
