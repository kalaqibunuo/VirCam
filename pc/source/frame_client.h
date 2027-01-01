#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/frame_wire.h"
#include "source/source_common.h"

namespace vircam {

// Client side of the host's FrameHub: keeps a named-pipe connection open on a background thread and
// hands every received frame to `onFrame`. Reconnects on its own; all calls are thread-safe.
class FrameClient {
public:
    using FrameHandler = std::function<void(const frame_wire::Frame& header, const uint8_t* nv12)>;

    FrameClient(FrameHandler onFrame, std::wstring pipeName);
    ~FrameClient();

    // Starts the thread and waits up to `timeoutMs` for the first successful connection.
    bool Start(uint32_t timeoutMs);
    void Stop();

    static std::wstring DefaultPipeName() { return L"\\\\.\\pipe\\vircam_frames_v1"; }
    // The format the host advertised at the last connection; false if there was none.
    bool GetInfo(frame_wire::Info& info) const;
    // Tells the host whether a consumer is reading (it can idle the phone when nobody does).
    void SetActive(bool active);

private:
    void ThreadMain();
    bool Session(HANDLE pipe);
    bool ReadExact(HANDLE pipe, void* data, size_t size);
    bool WriteMessage(HANDLE pipe, uint32_t tag, const void* payload, uint32_t payloadBytes);

    FrameHandler onFrame_;
    std::wstring pipeName_;
    std::thread thread_;
    HANDLE stopEvent_ = nullptr;
    HANDLE readEvent_ = nullptr;  // reader thread only
    HANDLE writeEvent_ = nullptr; // guarded by writeMutex_
    std::atomic<bool> stopping_{false};
    mutable std::mutex mutex_;
    frame_wire::Info info_{};
    bool haveInfo_ = false;
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    std::mutex writeMutex_;
};

} // namespace vircam
