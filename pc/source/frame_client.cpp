#include "source/frame_client.h"

#include <cstring>

namespace vircam {

FrameClient::FrameClient(FrameHandler onFrame, std::wstring pipeName)
    : onFrame_(std::move(onFrame)), pipeName_(std::move(pipeName)) {}

FrameClient::~FrameClient() {
    Stop();
}

bool FrameClient::Start(uint32_t timeoutMs) {
    if (thread_.joinable()) {
        return true;
    }
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    readEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    writeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (stopEvent_ == nullptr || readEvent_ == nullptr || writeEvent_ == nullptr) {
        return false;
    }
    stopping_ = false;
    thread_ = std::thread(&FrameClient::ThreadMain, this);

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        frame_wire::Info info{};
        if (GetInfo(info)) {
            return true;
        }
        if (GetTickCount64() >= deadline) {
            return false;
        }
        Sleep(10);
    }
}

void FrameClient::Stop() {
    stopping_ = true;
    if (stopEvent_) {
        SetEvent(stopEvent_);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (readEvent_) {
        CloseHandle(readEvent_);
        readEvent_ = nullptr;
    }
    if (writeEvent_) {
        CloseHandle(writeEvent_);
        writeEvent_ = nullptr;
    }
}

bool FrameClient::GetInfo(frame_wire::Info& info) const {
    std::lock_guard<std::mutex> lock(mutex_);
    info = info_;
    return haveInfo_;
}

void FrameClient::SetActive(bool active) {
    HANDLE pipe;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pipe = pipe_;
    }
    if (pipe != INVALID_HANDLE_VALUE) {
        frame_wire::Active message{active ? 1u : 0u};
        WriteMessage(pipe, frame_wire::kActiveTag, &message, sizeof(message));
    }
}

void FrameClient::ThreadMain() {
    SourceLog("FrameClient thread started (%ls)", pipeName_.c_str());
    while (!stopping_) {
        HANDLE pipe = CreateFileW(pipeName_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            WaitForSingleObject(stopEvent_, 500);
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pipe_ = pipe;
        }
        SourceLog("FrameClient connected to the host");
        Session(pipe);
        SourceLog("FrameClient disconnected from the host");
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pipe_ = INVALID_HANDLE_VALUE;
        }
        CancelIo(pipe);
        CloseHandle(pipe);
        WaitForSingleObject(stopEvent_, 300);
    }
}

bool FrameClient::Session(HANDLE pipe) {
    frame_wire::Hello hello{1};
    if (!WriteMessage(pipe, frame_wire::kHelloTag, &hello, sizeof(hello))) {
        return false;
    }

    uint8_t header[8];
    uint32_t tag = 0;
    uint32_t size = 0;
    if (!ReadExact(pipe, header, sizeof(header))) {
        return false;
    }
    memcpy(&tag, header, 4);
    memcpy(&size, header + 4, 4);
    if (tag != frame_wire::kInfoTag || size != sizeof(frame_wire::Info)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ReadExact(pipe, &info_, sizeof(info_))) {
            return false;
        }
        haveInfo_ = true;
        SourceLog("host advertises %ux%u@%u flags=%u", info_.width, info_.height, info_.fps, info_.colorFlags);
    }

    std::vector<uint8_t> pixels;
    for (;;) {
        if (!ReadExact(pipe, header, sizeof(header))) {
            return false;
        }
        memcpy(&tag, header, 4);
        memcpy(&size, header + 4, 4);
        if (tag != frame_wire::kFrameTag) {
            return false;
        }
        frame_wire::Frame frame{};
        if (size < sizeof(frame) || !ReadExact(pipe, &frame, sizeof(frame))) {
            return false;
        }
        const uint32_t pixelBytes = size - static_cast<uint32_t>(sizeof(frame));
        if (pixelBytes != frame_wire::Nv12Bytes(frame.width, frame.height)) {
            return false; // out of sync
        }
        pixels.resize(pixelBytes);
        if (!ReadExact(pipe, pixels.data(), pixelBytes)) {
            return false;
        }
        onFrame_(frame, pixels.data());
    }
}

bool FrameClient::ReadExact(HANDLE pipe, void* data, size_t size) {
    auto* bytes = static_cast<uint8_t*>(data);
    while (size > 0 && !stopping_) {
        OVERLAPPED overlapped{};
        overlapped.hEvent = readEvent_;
        DWORD read = 0;
        if (!ReadFile(pipe, bytes, static_cast<DWORD>(size), nullptr, &overlapped)
            && GetLastError() != ERROR_IO_PENDING) {
            return false;
        }
        HANDLE waits[] = {stopEvent_, readEvent_};
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
            CancelIo(pipe);
            return false;
        }
        if (!GetOverlappedResult(pipe, &overlapped, &read, FALSE) || read == 0) {
            return false;
        }
        bytes += read;
        size -= read;
    }
    return size == 0;
}

bool FrameClient::WriteMessage(HANDLE pipe, uint32_t tag, const void* payload, uint32_t payloadBytes) {
    std::lock_guard<std::mutex> lock(writeMutex_);
    uint8_t header[8];
    memcpy(header, &tag, 4);
    memcpy(header + 4, &payloadBytes, 4);
    auto Write = [&](const void* data, DWORD bytes) {
        OVERLAPPED overlapped{};
        overlapped.hEvent = writeEvent_;
        if (!WriteFile(pipe, data, bytes, nullptr, &overlapped) && GetLastError() != ERROR_IO_PENDING) {
            return false;
        }
        DWORD written = 0;
        return WaitForSingleObject(writeEvent_, 2000) == WAIT_OBJECT_0
            && GetOverlappedResult(pipe, &overlapped, &written, FALSE) && written == bytes;
    };
    return Write(header, sizeof(header)) && (payloadBytes == 0 || Write(payload, payloadBytes));
}

} // namespace vircam
