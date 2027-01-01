#include "core/frame_hub.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include <sddl.h>

namespace vircam {
namespace {

constexpr DWORD kPipeTimeoutMs = 1000;

bool ReadExact(HANDLE pipe, void* data, size_t size) {
    auto* bytes = static_cast<uint8_t*>(data);
    while (size > 0) {
        DWORD read = 0;
        if (!ReadFile(pipe, bytes, (DWORD)(size > 1 << 20 ? 1 << 20 : size), &read, nullptr) || read == 0) {
            return false;
        }
        bytes += read;
        size -= read;
    }
    return true;
}

// Overlapped write with a timeout, so a reader that stopped reading cannot pin its thread.
bool WriteAll(HANDLE pipe, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) {
        return false;
    }
    bool ok = true;
    while (size > 0 && ok) {
        OVERLAPPED overlapped{};
        overlapped.hEvent = event;
        DWORD chunk = (DWORD)(size > 1 << 20 ? 1 << 20 : size);
        if (!WriteFile(pipe, bytes, chunk, nullptr, &overlapped) && GetLastError() != ERROR_IO_PENDING) {
            ok = false;
            break;
        }
        DWORD written = 0;
        if (WaitForSingleObject(event, kPipeTimeoutMs) != WAIT_OBJECT_0
            || !GetOverlappedResult(pipe, &overlapped, &written, FALSE)) {
            CancelIo(pipe);
            ok = false;
            break;
        }
        bytes += written;
        size -= written;
    }
    CloseHandle(event);
    return ok;
}

bool WriteMessage(HANDLE pipe, uint32_t tag, const void* payload, uint32_t payloadBytes) {
    if (!WriteAll(pipe, &tag, sizeof(tag))) {
        return false;
    }
    if (!WriteAll(pipe, &payloadBytes, sizeof(payloadBytes))) {
        return false;
    }
    return payloadBytes == 0 || WriteAll(pipe, payload, payloadBytes);
}

// Consumes whatever the reader sent (Active messages). False when the pipe broke.
bool DrainIncoming(HANDLE pipe, std::vector<uint8_t>& pending, bool& active) {
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
            return false;
        }
        if (available == 0) {
            return true;
        }
        uint8_t buffer[256];
        DWORD read = 0;
        if (!ReadFile(pipe, buffer, (DWORD)std::min<size_t>(available, sizeof(buffer)), &read, nullptr)) {
            return false;
        }
        pending.insert(pending.end(), buffer, buffer + read);
        while (pending.size() >= 8) {
            uint32_t tag = 0;
            uint32_t size = 0;
            memcpy(&tag, pending.data(), 4);
            memcpy(&size, pending.data() + 4, 4);
            if (size > 64) {
                return false; // garbage
            }
            if (pending.size() < 8 + size) {
                break;
            }
            if (tag == frame_wire::kActiveTag && size == sizeof(frame_wire::Active)) {
                frame_wire::Active message{};
                memcpy(&message, pending.data() + 8, sizeof(message));
                active = message.active != 0;
            }
            pending.erase(pending.begin(), pending.begin() + 8 + size);
        }
    }
}

} // namespace

FrameHub::~FrameHub() {
    Stop();
}

bool FrameHub::Start(const std::wstring& pipeName) {
    if (running_) {
        return true;
    }
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stopEvent_ == nullptr) {
        return false;
    }
    pipeName_ = pipeName;
    running_ = true;
    try {
        server_ = std::thread(&FrameHub::ServerMain, this);
    } catch (const std::exception&) {
        running_ = false;
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        return false;
    }
    return true;
}

void FrameHub::Stop() {
    if (!running_) {
        return;
    }
    running_ = false;
    SetEvent(stopEvent_);

    // Unblocks a pending ConnectNamedPipe in the server thread.
    HANDLE dummy = CreateFileW(pipeName_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (dummy != INVALID_HANDLE_VALUE) {
        CloseHandle(dummy);
    }

    if (server_.joinable()) {
        server_.join();
    }
    CloseHandle(stopEvent_);
    stopEvent_ = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    latest_.reset();
}

void FrameHub::SetFormat(uint32_t width, uint32_t height, uint32_t fps, uint32_t colorFlags) {
    std::lock_guard<std::mutex> lock(mutex_);
    configured_.width = width;
    configured_.height = height;
    configured_.fps = fps;
    configured_.colorFlags = colorFlags;
}

void FrameHub::GetFormat(frame_wire::Info& info) {
    std::lock_guard<std::mutex> lock(mutex_);
    info = CurrentInfoLocked();
}

frame_wire::Info FrameHub::CurrentInfoLocked() {
    frame_wire::Info info = configured_;
    if (latest_) { // the live format wins once the phone streams
        info.width = latest_->header.width;
        info.height = latest_->header.height;
        info.colorFlags = latest_->header.colorFlags;
        info.fps = latest_->fps;
    }
    if (info.width == 0 || info.height == 0) {
        info.width = 1920;
        info.height = 1080;
    }
    if (info.fps == 0) {
        info.fps = 30;
    }
    return info;
}

void FrameHub::Publish(HubFrame&& frame) {
    std::lock_guard<std::mutex> lock(mutex_);
    latest_ = std::make_shared<HubFrame>(std::move(frame));
    ++version_;
    signal_.notify_all();
    fps_.fetch_add(1);
}

uint32_t FrameHub::ClientCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint32_t>(clients_.size());
}

uint32_t FrameHub::ActiveCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint32_t active = 0;
    for (const auto& client : clients_) {
        active += client->active ? 1 : 0;
    }
    return active;
}

void FrameHub::Forget(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = clients_.begin(); it != clients_.end(); ++it) {
        if ((*it)->id == id) {
            (*it)->thread.detach();
            clients_.erase(it);
            break;
        }
    }
    signal_.notify_all();
}

void FrameHub::ServerMain() {
    // Frame Server (LocalService) and LocalSystem must connect, and so must every interactive user.
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;BA)(A;;GA;;;IU)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr);
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.lpSecurityDescriptor = descriptor;

    while (running_) {
        HANDLE pipe = CreateNamedPipeW(pipeName_.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                       PIPE_UNLIMITED_INSTANCES, 256 * 1024, 256 * 1024, 0, &security);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(100);
            continue;
        }

        HANDLE connected = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED connect{};
        connect.hEvent = connected;
        BOOL pending = ConnectNamedPipe(pipe, &connect);
        bool accepted = !pending && GetLastError() == ERROR_PIPE_CONNECTED;
        if (!accepted) {
            HANDLE waits[] = {stopEvent_, connected};
            if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
                CancelIo(pipe);
                CloseHandle(connected);
                CloseHandle(pipe);
                break;
            }
            DWORD transferred = 0;
            accepted = GetOverlappedResult(pipe, &connect, &transferred, FALSE) != FALSE;
        }
        CloseHandle(connected);

        if (!accepted) {
            CloseHandle(pipe);
            continue;
        }

        auto client = std::make_unique<Client>();
        client->id = nextClientId_++;
        try {
            client->thread = std::thread(&FrameHub::ClientMain, this, pipe, client->id);
        } catch (const std::exception&) {
            CloseHandle(pipe);
            continue;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.push_back(std::move(client));
    }

    // Wait for the reader threads to notice `running_ == false`.
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (clients_.empty()) {
                break;
            }
        }
        Sleep(10);
    }
    if (descriptor) {
        LocalFree(descriptor);
    }
}

void FrameHub::ClientMain(HANDLE pipe, uint64_t id) {
    uint8_t header[8];
    frame_wire::Active hello{};
    bool active = false;
    bool ok = ReadExact(pipe, header, sizeof(header));
    uint32_t tag = 0;
    uint32_t size = 0;
    if (ok) {
        memcpy(&tag, header, 4);
        memcpy(&size, header + 4, 4);
        ok = tag == frame_wire::kHelloTag && size == sizeof(hello) && ReadExact(pipe, &hello, sizeof(hello));
    }

    frame_wire::Info info{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        info = CurrentInfoLocked();
    }
    ok = ok && WriteMessage(pipe, frame_wire::kInfoTag, &info, sizeof(info));

    uint64_t seen = 0;
    std::vector<uint8_t> pending;
    std::vector<uint8_t> packet;
    while (ok && running_) {
        std::shared_ptr<const HubFrame> frame;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            signal_.wait_for(lock, std::chrono::milliseconds(20), [&] { return version_ != seen || !running_; });
            if (!running_) {
                break;
            }
            if (version_ != seen) {
                seen = version_;
                frame = latest_;
            }
        }

        if (frame) {
            packet.resize(8 + sizeof(frame_wire::Frame) + frame->nv12.size());
            uint32_t payloadBytes = static_cast<uint32_t>(sizeof(frame_wire::Frame) + frame->nv12.size());
            memcpy(packet.data(), &frame_wire::kFrameTag, 4);
            memcpy(packet.data() + 4, &payloadBytes, 4);
            memcpy(packet.data() + 8, &frame->header, sizeof(frame_wire::Frame));
            if (!frame->nv12.empty()) {
                memcpy(packet.data() + 8 + sizeof(frame_wire::Frame), frame->nv12.data(), frame->nv12.size());
            }
            ok = WriteAll(pipe, packet.data(), packet.size());
        }
        if (ok) {
            ok = DrainIncoming(pipe, pending, active);
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& client : clients_) {
                if (client->id == id) {
                    client->active = active;
                }
            }
        }
    }
    CloseHandle(pipe);
    Forget(id);
}

} // namespace vircam
